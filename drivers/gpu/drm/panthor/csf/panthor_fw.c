// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora ltd. */

#ifdef CONFIG_ARM_ARCH_TIMER
#include <asm/arch_timer.h>
#endif

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/iopoll.h>
#include <linux/iosys-map.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>

#include "../panthor_device.h"
#include "panthor_fw.h"
#include "panthor_fw_iface.h"
#include "../panthor_fw_common.h"
#include "../panthor_gem.h"
#include "../panthor_gpu.h"
#include "../panthor_gpu_metrics.h"
#include "../panthor_hw.h"
#include "../panthor_mmu.h"
#include "../panthor_perf.h"
#include "../panthor_props.h"
#include "../panthor_regs.h"
#include "../panthor_sched.h"
#include "../panthor_trace.h"

#define MIN_CS_PER_CSG				8
#define MIN_CSGS				3
#define MAX_CSG_PRIO				0xf

#define CSF_GROUP_CONTROL_OFFSET		0x1000
#define CSF_STREAM_CONTROL_OFFSET		0x40
#define CSF_UNPRESERVED_REG_COUNT		4

/**
 * panthor_csf_fw_get_glb_iface() - Get the global interface
 * @ptdev: Device.
 *
 * Return: The global interface.
 */
struct panthor_csf_fw_global_iface *
panthor_csf_fw_get_glb_iface(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_iface *fw_iface = (struct panthor_csf_fw_iface *)ptdev->fw->iface;

	return &fw_iface->global;
}

/**
 * panthor_csf_fw_get_csg_iface() - Get a command stream group slot interface
 * @ptdev: Device.
 * @csg_slot: Index of the command stream group slot.
 *
 * Return: The command stream group slot interface.
 */
struct panthor_csf_fw_csg_iface *
panthor_csf_fw_get_csg_iface(struct panthor_device *ptdev, u32 csg_slot)
{
	struct panthor_csf_fw_iface *fw_iface = (struct panthor_csf_fw_iface *)ptdev->fw->iface;

	if (drm_WARN_ON(&ptdev->base, csg_slot >= MAX_CSGS))
		return NULL;

	return &fw_iface->groups[csg_slot];
}

/**
 * panthor_csf_fw_get_cs_iface() - Get a command stream slot interface
 * @ptdev: Device.
 * @csg_slot: Index of the command stream group slot.
 * @cs_slot: Index of the command stream slot.
 *
 * Return: The command stream slot interface.
 */
struct panthor_csf_fw_cs_iface *
panthor_csf_fw_get_cs_iface(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot)
{
	struct panthor_csf_fw_iface *fw_iface = (struct panthor_csf_fw_iface *)ptdev->fw->iface;

	if (drm_WARN_ON(&ptdev->base, csg_slot >= MAX_CSGS || cs_slot >= MAX_CS_PER_CSG))
		return NULL;

	return &fw_iface->streams[csg_slot][cs_slot];
}

/**
 * panthor_csf_fw_get_cs_iface_output() - Get a command stream slot output interface
 * @ptdev: Device.
 * @csg_slot: Index of the command stream group slot.
 * @cs_slot: Index of the command stream slot.
 *
 * Return: The command stream slot output interface.
 */
const struct panthor_csf_fw_cs_output_iface *
panthor_csf_fw_get_cs_iface_output(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot)
{
	struct panthor_csf_fw_cs_iface *cs_iface =
			panthor_csf_fw_get_cs_iface(ptdev, csg_slot, cs_slot);
	return cs_iface ? cs_iface->output : NULL;
}

/**
 * panthor_csf_fw_conv_timeout() - Convert a timeout into a cycle-count
 * @ptdev: Device.
 * @timeout_ns: Timeout expressed in nano-seconds.
 *
 * The FW has two timer sources: the GPU counter or arch-timer. We need
 * to express timeouts in term of number of cycles and specify which
 * timer source should be used.
 *
 * Return: A value suitable for timeout fields in the global interface.
 */
u32 panthor_csf_fw_conv_timeout(struct panthor_device *ptdev, u64 timeout_ns)
{
	bool use_cycle_counter = false;
	u32 timer_rate = 0;
	u64 mod_cycles;

#ifdef CONFIG_ARM_ARCH_TIMER
	timer_rate = arch_timer_get_cntfrq();
#endif

	if (!timer_rate) {
		use_cycle_counter = true;
		timer_rate = clk_get_rate(ptdev->clks.core.clk);
	}

	if (drm_WARN_ON(&ptdev->base, !timer_rate)) {
		/* We couldn't get a valid clock rate, let's just pick the
		 * maximum value so the FW still handles the core
		 * power on/off requests.
		 */
		return GLB_TIMER_VAL(~0) |
		       GLB_TIMER_SOURCE_GPU_COUNTER;
	}

	mod_cycles = mul_u64_u64_div_u64(timeout_ns, timer_rate,
					1000000000ull << 10);
	if (drm_WARN_ON(&ptdev->base, mod_cycles > GLB_TIMER_VAL(~0)))
		mod_cycles = GLB_TIMER_VAL(~0);

	return GLB_TIMER_VAL(mod_cycles) |
	       (use_cycle_counter ? GLB_TIMER_SOURCE_GPU_COUNTER : 0);
}

/**
 * panthor_csf_fw_get_csf_version() - Get CSF version
 * @ptdev: Device.
 *
 * Return: CSF version.
 */
static u32 panthor_csf_fw_get_csf_version(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	return glb_iface->control->version;
}

/**
 * panthor_csf_fw_alloc_suspend_buf_mem() - Allocate a suspend buffer for a command stream group.
 * @ptdev: Device.
 * @size: Size of the suspend buffer.
 *
 * Return: A valid pointer in case of success, an ERR_PTR() otherwise.
 */
struct panthor_kernel_bo *
panthor_csf_fw_alloc_suspend_buf_mem(struct panthor_device *ptdev, size_t size)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);

	trace_panthor_device_fw_alloc_suspend_buf(ptdev, fw_vm);

	return panthor_kernel_bo_create(ptdev, fw_vm, size,
					0,
					0,
					DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
					PANTHOR_VM_KERNEL_AUTO_VA, "suspend_buf");
}

/**
 * panthor_csf_fw_alloc_protm_suspend_buf_mem() - Allocate a protm suspend buffer
 * for a command stream group.
 * @ptdev: Device.
 * @size: Size of the protm suspend buffer.
 *
 * Return: A valid pointer in case of success, NULL if no protected heap, an ERR_PTR() otherwise.
 */
struct panthor_kernel_bo *
panthor_csf_fw_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev, size_t size)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);

	if (!ptdev->protm.heap)
		return NULL;

	trace_panthor_device_fw_alloc_protm_suspend_buf(ptdev, fw_vm);

	return panthor_kernel_bo_create(ptdev, fw_vm, size,
					DRM_PANTHOR_BO_NO_MMAP,
					DRM_PANTHOR_KBO_PROTECTED_HEAP,
					DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
					PANTHOR_VM_KERNEL_AUTO_VA, "protm_suspend_buf");
}

/**
 * panthor_csf_fw_alloc_csg_user_io_mem() - Allocate buffer for CS user input and output pages
 * of a command stream group.
 * @ptdev: Device
 *
 * Return: A valid pointer in case of success or else NULL or an ERR_PTR()
 */
struct panthor_kernel_bo *
panthor_csf_fw_alloc_csg_user_io_mem(struct panthor_device *ptdev)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	struct panthor_kernel_bo *mem;
	int ret;
	u32 bo_flags = ptdev->coherent ? DRM_PANTHOR_BO_WB_MMAP : 0;

	mem = panthor_kernel_bo_create(ptdev, fw_vm, 2 * PAGE_SIZE,
				       bo_flags,
				       0,
				       DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
				       DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
				       DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT,
				       PANTHOR_VM_KERNEL_AUTO_VA, "fw_io");
	if (IS_ERR(mem))
		return mem;

	ret = panthor_kernel_bo_vmap(mem);
	if (ret) {
		panthor_kernel_bo_destroy(mem);
		return ERR_PTR(ret);
	}

	memset(mem->kmap, 0, panthor_kernel_bo_size(mem));

	return mem;
}

static int panthor_init_cs_iface(struct panthor_device *ptdev,
				 unsigned int csg_idx, unsigned int cs_idx)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	struct panthor_csf_fw_csg_iface *csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_idx);
	struct panthor_csf_fw_cs_iface *cs_iface =
				panthor_csf_fw_get_cs_iface(ptdev, csg_idx, cs_idx);
	u64 shared_section_sz = panthor_kernel_bo_size(ptdev->fw->shared_section->mem);
	u32 iface_offset = CSF_GROUP_CONTROL_OFFSET +
			   (csg_idx * glb_iface->control->group_stride) +
			   CSF_STREAM_CONTROL_OFFSET +
			   (cs_idx * csg_iface->control->stream_stride);
	struct panthor_csf_fw_cs_iface *first_cs_iface =
		panthor_csf_fw_get_cs_iface(ptdev, 0, 0);

	trace_panthor_device_generic_work_guard(ptdev, "fw", "init_cs_iface");

	if (iface_offset + sizeof(*cs_iface) >= shared_section_sz)
		return -EINVAL;

	cs_iface->control = ptdev->fw->shared_section->mem->kmap + iface_offset;
	cs_iface->input = iface_fw_to_cpu_addr(ptdev, cs_iface->control->input_va);
	cs_iface->output = iface_fw_to_cpu_addr(ptdev, cs_iface->control->output_va);

	if (!cs_iface->input || !cs_iface->output) {
		drm_err(&ptdev->base, "Invalid stream control interface input/output VA");
		return -EINVAL;
	}

	if (cs_iface != first_cs_iface) {
		if (cs_iface->control->features != first_cs_iface->control->features) {
			drm_err(&ptdev->base, "Expecting identical CS slots");
			return -EINVAL;
		}
	} else {
		u32 reg_count = CS_FEATURES_WORK_REGS(cs_iface->control->features);

		ptdev->csif_info.cs_reg_count = reg_count;
		ptdev->csif_info.unpreserved_cs_reg_count = CSF_UNPRESERVED_REG_COUNT;
	}

	return 0;
}

static bool compare_csg(const struct panthor_csf_fw_csg_control_iface *a,
			const struct panthor_csf_fw_csg_control_iface *b)
{
	if (a->features != b->features)
		return false;
	if (a->suspend_size != b->suspend_size)
		return false;
	if (a->protm_suspend_size != b->protm_suspend_size)
		return false;
	if (a->stream_num != b->stream_num)
		return false;
	return true;
}

static int panthor_init_csg_iface(struct panthor_device *ptdev,
				  unsigned int csg_idx)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	struct panthor_csf_fw_csg_iface *csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_idx);
	u64 shared_section_sz = panthor_kernel_bo_size(ptdev->fw->shared_section->mem);
	u32 iface_offset = CSF_GROUP_CONTROL_OFFSET + (csg_idx * glb_iface->control->group_stride);
	unsigned int i;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "init_csg_iface");

	if (iface_offset + sizeof(*csg_iface) >= shared_section_sz)
		return -EINVAL;

	csg_iface->control =  ptdev->fw->shared_section->mem->kmap + iface_offset;
	csg_iface->input = iface_fw_to_cpu_addr(ptdev, csg_iface->control->input_va);
	csg_iface->output = iface_fw_to_cpu_addr(ptdev, csg_iface->control->output_va);

	if (csg_iface->control->stream_num < MIN_CS_PER_CSG ||
	    csg_iface->control->stream_num > MAX_CS_PER_CSG)
		return -EINVAL;

	if (!csg_iface->input || !csg_iface->output) {
		drm_err(&ptdev->base, "Invalid group control interface input/output VA");
		return -EINVAL;
	}

	if (csg_idx > 0) {
		struct panthor_csf_fw_csg_iface *first_csg_iface =
			panthor_csf_fw_get_csg_iface(ptdev, 0);

		if (!compare_csg(first_csg_iface->control, csg_iface->control)) {
			drm_err(&ptdev->base, "Expecting identical CSG slots");
			return -EINVAL;
		}
	}

	for (i = 0; i < csg_iface->control->stream_num; i++) {
		int ret = panthor_init_cs_iface(ptdev, csg_idx, i);

		if (ret)
			return ret;
	}

	return 0;
}

static u32 panthor_get_instr_features(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	if (glb_iface->control->version < CSF_IFACE_VERSION(1, 1, 0))
		return 0;

	return glb_iface->control->instr_features;
}

/**
 * panthor_csf_fw_init_ifaces() - Initialize firmware interfaces
 * for a command stream group.
 * @ptdev: Device.
 *
 * Return: 0 on success or error code on failure.
 */
static int panthor_csf_fw_init_ifaces(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_iface *fw_iface;
	struct panthor_csf_fw_global_iface *glb_iface;
	unsigned int i;

	if (!ptdev->fw->shared_section->mem->kmap)
		return -EINVAL;

	fw_iface = drmm_kzalloc(&ptdev->base, sizeof(*fw_iface), GFP_KERNEL);
	if (!fw_iface)
		return -ENOMEM;

	ptdev->fw->iface = fw_iface;
	glb_iface = &fw_iface->global;

	spin_lock_init(&ptdev->fw_glb_iface_lock);
	mutex_init(&glb_iface->input_idle_timer.lock);

	glb_iface->progress_timer_kcycles = PROGRESS_TIMEOUT_KCYCLES;
	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_SOI))
		glb_iface->input_idle_timer.value_ns = IDLE_HYSTERESIS_WITH_SOI_NS;
	else
		glb_iface->input_idle_timer.value_ns = IDLE_HYSTERESIS_NS;
	glb_iface->control = ptdev->fw->shared_section->mem->kmap;

	if (!glb_iface->control->version) {
		drm_err(&ptdev->base, "Firmware version is 0. Firmware may have failed to boot");
		return -EINVAL;
	}

	glb_iface->input = iface_fw_to_cpu_addr(ptdev, glb_iface->control->input_va);
	glb_iface->output = iface_fw_to_cpu_addr(ptdev, glb_iface->control->output_va);
	if (!glb_iface->input || !glb_iface->output) {
		drm_err(&ptdev->base, "Invalid global control interface input/output VA");
		return -EINVAL;
	}

	if (glb_iface->control->group_num > MAX_CSGS ||
	    glb_iface->control->group_num < MIN_CSGS) {
		drm_err(&ptdev->base, "Invalid number of control groups");
		return -EINVAL;
	}

	spin_lock_init(&ptdev->fw_cs_iface_lock);

	for (i = 0; i < glb_iface->control->group_num; i++) {
		int ret = panthor_init_csg_iface(ptdev, i);

		if (ret)
			return ret;
	}

	ptdev->instr_info.trace_max_event_size_log2 = GLB_INSTR_FEATURES_EVENT_SIZE_MAX(
		glb_iface->control->instr_features);
	ptdev->instr_info.trace_write_idx_update_rate = GLB_INSTR_FEATURES_OFFSET_UPDATE_RATE(
		glb_iface->control->instr_features);

	drm_info(&ptdev->base, "CSF FW using interface v%d.%d.%d, Features %#x Instrumentation features %#x",
		 CSF_IFACE_VERSION_MAJOR(glb_iface->control->version),
		 CSF_IFACE_VERSION_MINOR(glb_iface->control->version),
		 CSF_IFACE_VERSION_PATCH(glb_iface->control->version),
		 glb_iface->control->features,
		 panthor_get_instr_features(ptdev));

	return 0;
}

static int panthor_csf_fw_glb_idle_timer_enable(struct panthor_device *ptdev, bool enable)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	u32 acked;

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
			       enable ? GLB_IDLE_ENABLE : 0, GLB_IDLE_ENABLE);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	return panthor_csf_fw_glb_wait_acks(ptdev, GLB_IDLE_ENABLE, &acked, FW_REQ_TIMEOUT_MS);
}

/**
 * panthor_csf_fw_glb_iface_input_idle_timer_set_ns() - Configure idle timer.
 * @ptdev: Device.
 * @value_ns: Timer value in ns.
 *
 * Return: 0 on success or error code on failure.
 */
static int panthor_csf_fw_glb_iface_input_idle_timer_set_ns(struct panthor_device *ptdev,
							    u64 value_ns)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	int ret, cookie;

	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		return ret;

	if (!drm_dev_enter(&ptdev->base, &cookie)) {
		ret = -EBUSY;
		goto drm_dev_failed;
	}

	mutex_lock(&glb_iface->input_idle_timer.lock);

	ret = panthor_csf_fw_glb_idle_timer_enable(ptdev, false);
	if (ret) {
		drm_err(&ptdev->base, "Idle timer disable timedout");
		goto timer_disable_failed;
	}

	glb_iface->input_idle_timer.value_ns = value_ns;
	glb_iface->input->idle_timer = panthor_csf_fw_conv_timeout(ptdev, value_ns);

	ret = panthor_csf_fw_glb_idle_timer_enable(ptdev, true);
	if (ret)
		drm_err(&ptdev->base, "Idle timer enable timedout");

timer_disable_failed:
	mutex_unlock(&glb_iface->input_idle_timer.lock);
	drm_dev_exit(cookie);

drm_dev_failed:
	pm_runtime_put_autosuspend(ptdev->base.dev);
	return ret;
}

/**
 * panthor_csf_fw_init_global_iface() - Initialize firmware global interface.
 * @ptdev: Device.
 *
 * Return: 0 on success or error code on failure.
 */
static void panthor_csf_fw_init_global_iface(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	u32 pwroff_time;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "init_global_iface");

	/* Enable all cores. */
	glb_iface->input->core_en_mask = panthor_hw_get_shader_present(ptdev);

	/* Setup timers. */
	pwroff_time = ptdev->always_on ? 0 :
		panthor_csf_fw_conv_timeout(ptdev, PWROFF_HYSTERESIS_US * NSEC_PER_USEC);
	glb_iface->input->poweroff_timer = pwroff_time;
	glb_iface->input->progress_timer = glb_iface->progress_timer_kcycles;
	glb_iface->input->idle_timer =
		panthor_csf_fw_conv_timeout(ptdev, glb_iface->input_idle_timer.value_ns);

	/* Enable interrupts we care about.
	 *
	 * GLB_PROTM_ENTER and GLB_PROTM_EXIT interrupts are only
	 * relevant if a protected memory heap is present.
	 */
	glb_iface->input->ack_irq_mask = GLB_CFG_ALLOC_EN |
					 GLB_PING |
					 GLB_CFG_PROGRESS_TIMER |
					 GLB_CFG_POWEROFF_TIMER |
					 GLB_IDLE_ENABLE |
					 GLB_PERFCNT_ENABLE |
					 GLB_IDLE |
					 GLB_FATAL |
					 GLB_FWCFG_UPDATE |
					 (ptdev->protm.heap ?
					 (GLB_PROTM_ENTER | GLB_PROTM_EXIT) : 0);

	if (panthor_csf_fw_get_csf_version(ptdev) >= CSF_IFACE_VERSION(4, 0, 0))
		glb_iface->input->ack_irq_mask |= GLB_STATE_MASK;

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
			       GLB_IDLE_ENABLE | GLB_COUNTER_EN,
			       GLB_IDLE_ENABLE | GLB_COUNTER_EN);
	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack,
			       GLB_CFG_ALLOC_EN |
			       GLB_CFG_POWEROFF_TIMER |
			       GLB_CFG_PROGRESS_TIMER);

	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
}

/**
 * panthor_csf_fw_glb_event_is_fatal() - Read global event is fatal or not.
 * @ptdev: Device.
 *
 * Return: True if it is fatal event or false.
 */
static bool panthor_csf_fw_glb_event_is_fatal(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface;
	u32 ack;

	glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	ack = READ_ONCE(glb_iface->output->ack);

	return ack & GLB_FATAL;
}

static bool panthor_csf_fw_mcu_active(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	bool active;

	active = gpu_read(ptdev, MCU_CTRL_REG(ptdev, MCU_STATUS)) != MCU_STATUS_HALT;

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PWR_CONTROL))
		active &= (GLB_STATE_GET(glb_iface->output->ack) == GLB_STATE_ACTIVE);

	return active;
}

static bool panthor_csf_fw_mcu_halted(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	bool halted = false;

	halted = gpu_read(ptdev, MCU_CTRL_REG(ptdev, MCU_STATUS)) == MCU_STATUS_HALT;
	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PWR_CONTROL))
		halted &= (GLB_STATE_GET(glb_iface->output->ack) == GLB_STATE_HALT);

	return halted;
}

/**
 * panthor_csf_fw_halt_mcu() - Halt MCU.
 * @ptdev: Device.
 */
static void panthor_csf_fw_halt_mcu(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PWR_CONTROL))
		panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface,
				req, GLB_STATE(GLB_STATE_HALT), GLB_STATE_MASK);
	else
		panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface,
				req, GLB_HALT, GLB_HALT);

	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	trace_panthor_device_generic_state(ptdev, "fw", "halted");
}

/**
 * panthor_csf_fw_mcu_set_active() - Set MCU active.
 * @ptdev: Device.
 */
static void panthor_csf_fw_mcu_set_active(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PWR_CONTROL))
		panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
				GLB_STATE(GLB_STATE_ACTIVE), GLB_STATE_MASK);
	else
		panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, 0, GLB_HALT);
}

/**
 * panthor_csf_fw_wait_mcu_active() - Wait for MCU to become active.
 * @ptdev: Device.
 * Returns:
 *  0 on success (MCU became active within the timeout),
 *  -ETIMEDOUT if the MCU did not become active in the expected time.
 */
static int panthor_csf_fw_wait_mcu_active(struct panthor_device *ptdev)
{
	bool active = false;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "wait_mcu_active");

	if (read_poll_timeout_atomic(panthor_csf_fw_mcu_active, active, active, 10,
				      MCU_STATUS_TIMEOUT_US, 0, ptdev)) {
		drm_warn(&ptdev->base, "Timed out waiting for MCU to go active");
		return -ETIMEDOUT;
	}
	return 0;
}

/**
 * panthor_csf_fw_wait_mcu_halted() - Wait for the MCU to enter the halted state.
 * @ptdev: Device.
 *
 * Return:
 *  0          - MCU entered the halted state successfully.
 *  -ETIMEDOUT - MCU did not halt within the expected timeout window.
 */
static int panthor_csf_fw_wait_mcu_halted(struct panthor_device *ptdev)
{
	bool halted = false;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "wait_mcu_halted");

	if (read_poll_timeout_atomic(panthor_csf_fw_mcu_halted, halted, halted, 10,
				     MCU_STATUS_TIMEOUT_US, 0, ptdev)) {
		drm_warn(&ptdev->base, "Timed out waiting for MCU to halt");
		return -ETIMEDOUT;
	}
	return 0;
}

/**
 * panthor_csf_fw_glb_wait_acks() - Wait for global requests to be acknowledged.
 * @ptdev: Device.
 * @req_mask: Mask of requests to wait for.
 * @acked: Pointer to field that's updated with the acked requests.
 * If the function returns 0, *acked == req_mask.
 * @timeout_ms: Timeout expressed in milliseconds.
 *
 * Return: 0 on success, -ETIMEDOUT otherwise.
 */
int panthor_csf_fw_glb_wait_acks(struct panthor_device *ptdev,
			     u32 req_mask, u32 *acked,
			     u32 timeout_ms)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	trace_panthor_device_generic_work_guard(ptdev, "fw", "glb_wait_acks");

	/* GLB_HALT doesn't get acked through the FW interface. */
	if (drm_WARN_ON(&ptdev->base, req_mask & (~GLB_REQ_MASK | GLB_HALT)))
		return -EINVAL;

	return panthor_fw_wait_acks(ptdev, &glb_iface->input->req,
				    &glb_iface->output->ack,
				    req_mask, acked, timeout_ms, 0);
}

/**
 * panthor_csf_fw_csg_wait_acks() - Wait for command stream group requests to be acknowledged.
 * @ptdev: Device.
 * @csg_slot: CSG slot ID.
 * @req_mask: Mask of requests to wait for.
 * @acked: Pointer to field that's updated with the acked requests.
 * If the function returns 0, *acked == req_mask.
 * @timeout_ms: Timeout expressed in milliseconds.
 * @csg_suspend_id_bm: Suspending CSG id bit mask.
 *
 * Return: 0 on success, -ETIMEDOUT otherwise.
 */
int panthor_csf_fw_csg_wait_acks(struct panthor_device *ptdev, u32 csg_slot,
			     u32 req_mask, u32 *acked, u32 timeout_ms, u32 csg_suspend_id_bm)
{
	struct panthor_csf_fw_csg_iface *csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_slot);
	int ret;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "csg_wait_acks");

	if (drm_WARN_ON(&ptdev->base, req_mask & ~CSG_REQ_MASK))
		return -EINVAL;

	ret = panthor_fw_wait_acks(ptdev, &csg_iface->input->req,
				   &csg_iface->output->ack,
				   req_mask, acked, timeout_ms, csg_suspend_id_bm);

	/*
	 * Check that all bits in the state field were updated, if any mismatch
	 * then clear all bits in the state field. This allows code to do
	 * (acked & CSG_STATE_MASK) and get the right value.
	 */

	if ((*acked & CSG_STATE_MASK) != CSG_STATE_MASK)
		*acked &= ~CSG_STATE_MASK;

	return ret;
}

/**
 * panthor_csf_fw_pre_reset() - Call before a reset.
 * @ptdev: Device.
 * @on_hang: true if the reset was triggered on a GPU hang.
 *
 * If the reset is not triggered on a hang, we try to gracefully halt the
 * MCU, so we can do a fast-reset when panthor_fw_post_reset() is called.
 */
static void panthor_csf_fw_pre_reset(struct panthor_device *ptdev, bool on_hang)
{
	if (!on_hang) {
		if (panthor_csf_fw_wait_mcu_active(ptdev))
			return;

		panthor_csf_fw_halt_mcu(ptdev);
		if (panthor_csf_fw_wait_mcu_halted(ptdev))
			drm_warn(&ptdev->base, "Failed to cleanly suspend MCU");
		else
			ptdev->fw->fast_reset = true;
	}
}

/**
 * panthor_csf_fw_ring_csg_doorbells() - Ring command stream group doorbells.
 * @ptdev: Device.
 * @csg_mask: Bitmask encoding the command stream group doorbells to ring.
 *
 * This function is toggling bits in the doorbell_req and ringing the
 * global doorbell. It doesn't require a user doorbell to be attached to
 * the group.
 */
void panthor_csf_fw_ring_csg_doorbells(struct panthor_device *ptdev, u32 csg_mask)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface,
			doorbell_req, doorbell_ack, csg_mask);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
}

/**
 * panthor_csf_fw_toggle_ping_req() - Trigger a PING_REQ to the firmware.
 * @ptdev: Device.
 *
 * Return:
 *  0 on success,
 *  -ETIMEDOUT if the ping request fails to trigger or is not acknowledged.
 */
static int panthor_csf_fw_toggle_ping_req(struct panthor_device *ptdev)
{
	u32 acked;
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack, GLB_PING);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	return panthor_csf_fw_glb_wait_acks(ptdev, GLB_PING, &acked, PING_TIMEOUT_MS);
}

/**
 * panthor_csf_fw_toggle_fwcfg_update() - Send a FIRMWARE_CONFIG_UPDATE to the firmware.
 * @ptdev: Device.
 *
 * Return:
 *  0 on success,
 *  -ETIMEDOUT if the request fails to trigger or is not acknowledged.
 */
static int panthor_csf_fw_toggle_fwcfg_update(struct panthor_device *ptdev)
{
	int ret;
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	/* This can be called repeatedly between doorbell rings, as glb_iface->input->req is
	 * toggled against glb_iface->input->ack, so FW will always see GLB_FWCFG_UPDATE as
	 * updated.
	 */
	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack, GLB_FWCFG_UPDATE);

	/* Try to apply the FWCFG update only if device is in active state,
	 * otherwise the new config will be applied when the device resumes.
	 */
	ret = -EAGAIN;
	if (pm_runtime_get_if_in_use(ptdev->base.dev) > 0) {
		u32 acked;

		gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
		ret = panthor_csf_fw_glb_wait_acks(ptdev, GLB_FWCFG_UPDATE, &acked,
						   FW_REQ_TIMEOUT_MS);

		pm_runtime_put_autosuspend(ptdev->base.dev);
	}

	return ret;
}

static u32 panthor_csf_fw_get_max_csgs(struct panthor_device *ptdev)
{
	return MAX_CSGS;
}

/**
 * panthor_csf_fw_get_hdr_size() - Get FW header size
 *
 * Return: FW header size.
 */
static u32 panthor_csf_fw_get_hdr_size(void)
{
	return sizeof(struct panthor_csf_fw_binary_hdr);
}

/**
 * panthor_csf_fw_validate_header() - Validate FW binary header
 * @ptdev: Device.
 * @header: FW binary header.
 * @req_size: Requested FW size.
 * @fw_size: Pointer to store actual FW size.
 *
 * Return: 0 on success or error code on failure.
 */
static int panthor_csf_fw_validate_header(struct panthor_device *ptdev,
		void *header, u32 req_size, u32 *fw_size)
{
	struct panthor_csf_fw_binary_hdr *hdr = (struct panthor_csf_fw_binary_hdr *)header;

	if (!header || !fw_size)
		return -EINVAL;

	if (hdr->magic != CSF_FW_BINARY_HEADER_MAGIC) {
		drm_err(&ptdev->base, "Invalid firmware magic\n");
		return -EINVAL;
	}

	if (hdr->major != CSF_FW_BINARY_HEADER_MAJOR_MAX) {
		drm_err(&ptdev->base, "Unsupported firmware binary header version %d.%d (expected %d.x)\n",
			hdr->major, hdr->minor, CSF_FW_BINARY_HEADER_MAJOR_MAX);
		return -EINVAL;
	}

	if (hdr->size > req_size) {
		drm_err(&ptdev->base, "Firmware image is truncated\n");
		return -EINVAL;
	}

	*fw_size = hdr->size;
	return 0;
}

static const struct panthor_fw_iface_ops panthor_csf_fw_iface_ops = {
	.get_hdr_size		= panthor_csf_fw_get_hdr_size,
	.validate_header	= panthor_csf_fw_validate_header,
	.mcu_set_active		= panthor_csf_fw_mcu_set_active,
	.halt_mcu		= panthor_csf_fw_halt_mcu,
	.wait_mcu_active	= panthor_csf_fw_wait_mcu_active,
	.wait_mcu_halted	= panthor_csf_fw_wait_mcu_halted,
	.init_global_iface	= panthor_csf_fw_init_global_iface,
	.init_ifaces		= panthor_csf_fw_init_ifaces,
	.glb_event_is_fatal	= panthor_csf_fw_glb_event_is_fatal,
	.toggle_ping_req	= panthor_csf_fw_toggle_ping_req,
	.toggle_fwcfg_update	= panthor_csf_fw_toggle_fwcfg_update,
	.set_idle_timer_ns	= panthor_csf_fw_glb_iface_input_idle_timer_set_ns,
	.get_csf_version	= panthor_csf_fw_get_csf_version,
	.get_max_csgs		= panthor_csf_fw_get_max_csgs,
	.pre_reset		= panthor_csf_fw_pre_reset,
};

void panthor_csf_fw_init_iface_ops(struct panthor_device *ptdev)
{
	ptdev->fw->iface_ops = &panthor_csf_fw_iface_ops;
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/mocks/csf/panthor_mock_fw_csf.c"
#endif
