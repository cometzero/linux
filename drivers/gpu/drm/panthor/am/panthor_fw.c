// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifdef CONFIG_ARM_ARCH_TIMER
#include <asm/arch_timer.h>
#endif

#include <linux/align.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/vmalloc.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/iopoll.h>
#include <linux/iosys-map.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

#include <kunit/static_stub.h>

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
#include "../panthor_pwr.h"
#include "../panthor_regs.h"
#include "panthor_sched.h"
#include "../panthor_sched.h"
#include "../panthor_trace.h"

#define MIN_CSGS				3
#define MAX_CSG_PRIO				0xf

#define CSF_GROUP_CONTROL_OFFSET		0x1000
#define CSF_STREAM_CONTROL_OFFSET		0x40
#define CSF_UNPRESERVED_REG_COUNT		4

#define AM_FW	2
/**
 * struct panthor_am_fw_iface - FW interfaces
 */
struct panthor_am_fw_iface {
	/** @global: Global interface. */
	struct panthor_am_fw_global_iface global;

	/** @csgs: Group slot interfaces. */
	struct panthor_am_fw_csg_iface *csgs;

	/** @csg_set_kbo: FW memory allocated for CSG_SET_INPUT interface. */
	struct panthor_kernel_bo *csg_set_kbo;

	/** @csg_set_priv_kbo: FW memory allocated for CSG_SET_PRIV block. */
	struct panthor_kernel_bo *csg_set_priv_kbo;

	/** @csg_cs_input_array_va_node: Virtual memory node for CSG_INPUT_BLOCK array. */
	struct drm_mm_node csg_cs_input_array_va_node;

	/** @csg_cs_output_array_va_node: Virtual memory node for CSG_OUTPUT_BLOCK array. */
	struct drm_mm_node csg_cs_output_array_va_node;

	/** @csg_user_input_array_va_node: Virtual memory node for CSG_USER_INPUT block array. */
	struct drm_mm_node csg_user_input_array_va_node;

	/** @csg_user_output_array_va_node: Virtual memory node for CSG_USER_OUTPUT block array. */
	struct drm_mm_node csg_user_output_array_va_node;

	/** @csg_priv_buf_array_va_node: Virtual memory node for CSG_PRIV array. */
	struct drm_mm_node csg_priv_buf_array_va_node;

	/** @csg_priv_hw_buf_array_va_node: Virtual memory node for CSG_PRIV_HW array. */
	struct drm_mm_node csg_priv_hw_buf_array_va_node;

	/** @csg_protm_priv_buf_array_va_node: Virtual memory node for CSG_PROTM_PRIV array */
	struct drm_mm_node csg_protm_priv_buf_array_va_node;

	/** @csg_protm_priv_hw_buf_array_va_node: Virtual memory node for CSG_PROTM_PRIV_HW array */
	struct drm_mm_node csg_protm_priv_hw_buf_array_va_node;

	/** @glb_ctx_input_array_va_node: Virtual memory node for CTX_INPUT_BLOCK array */
	struct drm_mm_node glb_ctx_input_array_va_node;

	/** @glb_ctx_priv_array_va_node: Virtual memory node for CTX_PRIV array */
	struct drm_mm_node glb_ctx_priv_array_va_node;
};

/**
 * panthor_am_fw_get_glb_iface() - Get the global interface
 * @ptdev: Device.
 *
 * Return: The global interface.
 */
struct panthor_am_fw_global_iface *
panthor_am_fw_get_glb_iface(struct panthor_device *ptdev)
{
	struct panthor_am_fw_iface *fw_iface =
				(struct panthor_am_fw_iface *)ptdev->fw->iface;
	return &fw_iface->global;
}

/**
 * panthor_am_fw_conv_timeout() - Convert a timeout into a cycle-count
 * @ptdev: Device.
 * @timeout_ns: Timeout expressed in nano-seconds.
 *
 * The FW has two timer sources: the GPU counter or arch-timer. We need
 * to express timeouts in term of number of cycles and specify which
 * timer source should be used.
 *
 * Return: A value suitable for timeout fields in the global interface.
 */
u32 panthor_am_fw_conv_timeout(struct panthor_device *ptdev, u64 timeout_ns)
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
 * panthor_am_fw_get_csg_iface() - Get a command stream group slot interface
 * @ptdev: Device.
 * @csg_slot: Index of the command stream group slot.
 *
 * Return: The command stream group slot interface.
 */
struct panthor_am_fw_csg_iface *
panthor_am_fw_get_csg_iface(struct panthor_device *ptdev, u32 csg_slot)
{
	KUNIT_STATIC_STUB_REDIRECT(panthor_fw_get_csg_iface, ptdev, csg_slot);
	struct panthor_am_fw_iface *fw_iface;

	if (drm_WARN_ON(&ptdev->base, csg_slot >= MAX_CSGS))
		return NULL;

	fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;

	return &fw_iface->csgs[csg_slot];
}

struct panthor_am_fw_cs_input_iface *
panthor_am_fw_get_cs_iface_input(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot)
{
	struct panthor_am_fw_iface *fw_iface;

	if (drm_WARN_ON(&ptdev->base, csg_slot >= MAX_CSGS || cs_slot >= MAX_CS_PER_CSG))
		return NULL;

	fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;

	return (void *)fw_iface->csgs[csg_slot].input + CSG_INPUT_BLOCK_SIZE +
		(cs_slot * CS_KERNEL_INPUT_BLOCK_SIZE);
}

struct panthor_am_fw_cs_output_iface *
panthor_am_fw_get_cs_iface_output(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;

	if (drm_WARN_ON(&ptdev->base, csg_slot >= MAX_CSGS || cs_slot >= MAX_CS_PER_CSG))
		return NULL;

	return (void *)fw_iface->csgs[csg_slot].output + CSG_OUTPUT_BLOCK_SIZE +
		(cs_slot * CS_KERNEL_OUTPUT_BLOCK_SIZE);
}

/**
 * panthor_am_fw_get_csf_version() - Get the CSF firmware version.
 * @ptdev: Device
 *
 * Return: CSF version as a 32-bit value.
 */
static u32 panthor_am_fw_get_csf_version(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	return (u32)glb_iface->control->version & GENMASK(30, 0);
}

u32 panthor_am_fw_get_idle_timer_config(struct panthor_device *ptdev)
{
	u32 config = GLB_IDLE_TIMER_CFG_SYNC_WAIT_SYSTEM;

	if (panthor_yield_enabled(ptdev))
		config |= GLB_IDLE_TIMER_CFG_YIELD_ON_IDLE;

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_SOI) &&
	    (ptdev->base.dev->power.autosuspend_delay > 0) &&
	    !ptdev->always_on)
		config |= GLB_IDLE_TIMER_CFG_SLEEP_ON_IDLE;

	return config;
}

static u32 panthor_am_fw_get_empty_config(struct panthor_device *ptdev)
{
	return EMPTY_CFG_TIMER_SOURCE_SYSTEM_TS | EMPTY_CFG_TS_SHIFT;
}

#define get_csg_array_gpu_va(ptdev, csg_array_name, csg_slot) \
({ \
	struct panthor_am_fw_global_iface *_glb_iface = panthor_am_fw_get_glb_iface(ptdev); \
	_glb_iface->control->csg_array_name ## _array_va + ((csg_slot) * \
		_glb_iface->control->csg_array_name ## _array_elem_stride); \
})

#define get_csg_array_elem_size(ptdev, csg_array_name) \
({ \
	struct panthor_vm *_vm = panthor_fw_vm(ptdev); \
	const u64 vm_page_size = panthor_vm_page_size(_vm); \
	struct panthor_am_fw_global_iface *_glb_iface = panthor_am_fw_get_glb_iface(ptdev); \
	ALIGN(_glb_iface->control->csg_array_name ## _array_elem_size, vm_page_size); \
})

/**
 * panthor_am_fw_alloc_suspend_buf_mem() - Allocate a suspend buffer for a command stream group.
 * @ptdev: Device.
 *
 * Return: A valid pointer in case of success, an ERR_PTR() otherwise.
 */
struct panthor_kernel_bo *
panthor_am_fw_alloc_suspend_buf_mem(struct panthor_device *ptdev)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 aligned_fw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_priv_buf);
	u64 aligned_hw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_priv_hw_buf);
	u64 size = aligned_fw_priv_elem_size + aligned_hw_priv_elem_size;

	trace_panthor_device_fw_alloc_suspend_buf(ptdev, fw_vm);

	return panthor_kernel_bo_create(ptdev, fw_vm, size,
					DRM_PANTHOR_BO_NO_MMAP,
					DRM_PANTHOR_KBO_SKIP_GPU_MAP,
					0,
					0, "suspend_buf");

}

/**
 * panthor_am_fw_alloc_protm_suspend_buf_mem() - Allocate a protm suspend buffer
 * for a command stream group.
 * @ptdev: Device.
 *
 * Return: A valid pointer in case of success, NULL if no protected heap, an ERR_PTR() otherwise.
 */
struct panthor_kernel_bo *
panthor_am_fw_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 aligned_fw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_protm_priv_buf);
	u64 aligned_hw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_protm_priv_hw_buf);
	u64 size = aligned_fw_priv_elem_size + aligned_hw_priv_elem_size;

	if (!ptdev->protm.heap)
		return NULL;

	trace_panthor_device_fw_alloc_protm_suspend_buf(ptdev, fw_vm);

	return panthor_kernel_bo_create(ptdev, fw_vm, size,
					DRM_PANTHOR_BO_NO_MMAP,
					DRM_PANTHOR_KBO_PROTECTED_HEAP |
					DRM_PANTHOR_KBO_SKIP_GPU_MAP,
					0,
					0, "protm_suspend_buf");
}

int panthor_am_fw_map_suspend_buf_mem(struct panthor_device *ptdev,
				   struct panthor_kernel_bo *kbo, u32 csg_slot,
				   bool is_protected)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 fw_priv_gpu_va, hw_priv_gpu_va;
	u64 aligned_fw_priv_elem_size, aligned_hw_priv_elem_size;
	int ret;

	if (!is_protected) {
		fw_priv_gpu_va = get_csg_array_gpu_va(ptdev, csg_priv_buf, csg_slot);
		hw_priv_gpu_va = get_csg_array_gpu_va(ptdev, csg_priv_hw_buf, csg_slot);
		aligned_fw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_priv_buf);
		aligned_hw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_priv_hw_buf);
	} else {
		fw_priv_gpu_va = get_csg_array_gpu_va(ptdev, csg_protm_priv_buf, csg_slot);
		hw_priv_gpu_va = get_csg_array_gpu_va(ptdev, csg_protm_priv_hw_buf, csg_slot);
		aligned_fw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_protm_priv_buf);
		aligned_hw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_protm_priv_hw_buf);
	}

	ret = panthor_vm_map_bo_range(fw_vm, to_panthor_bo(kbo->obj),
				      aligned_fw_priv_elem_size,
				      aligned_hw_priv_elem_size,
				      hw_priv_gpu_va,
				      DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC);
	if (ret)
		return ret;

	ret = panthor_vm_map_bo_range(fw_vm, to_panthor_bo(kbo->obj),
				      0,
				      aligned_fw_priv_elem_size,
				      fw_priv_gpu_va,
				      DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC);
	if (ret)
		goto unmap_hw_priv;

	return 0;

unmap_hw_priv:
	panthor_vm_unmap_range(fw_vm, hw_priv_gpu_va, aligned_hw_priv_elem_size);
	return ret;
}

void panthor_am_fw_unmap_suspend_buf_mem(struct panthor_device *ptdev,
				      struct panthor_kernel_bo *kbo, u32 csg_slot,
				      bool is_protected)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 fw_priv_gpu_va, hw_priv_gpu_va;
	u64 aligned_fw_priv_elem_size, aligned_hw_priv_elem_size;

	if (!is_protected) {
		fw_priv_gpu_va = get_csg_array_gpu_va(ptdev, csg_priv_buf, csg_slot);
		hw_priv_gpu_va = get_csg_array_gpu_va(ptdev, csg_priv_hw_buf, csg_slot);
		aligned_fw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_priv_buf);
		aligned_hw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_priv_hw_buf);
	} else {
		fw_priv_gpu_va = get_csg_array_gpu_va(ptdev, csg_protm_priv_buf, csg_slot);
		hw_priv_gpu_va = get_csg_array_gpu_va(ptdev, csg_protm_priv_hw_buf, csg_slot);
		aligned_fw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_protm_priv_buf);
		aligned_hw_priv_elem_size = get_csg_array_elem_size(ptdev, csg_protm_priv_hw_buf);
	}

	panthor_vm_map_bo_range(fw_vm,
				to_panthor_bo(ptdev->fw->dummy_csg_priv_kbo->obj), 0,
				aligned_fw_priv_elem_size, fw_priv_gpu_va,
				DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
				DRM_PANTHOR_VM_BIND_OP_MAP_READONLY |
				DRM_PANTHOR_VM_BIND_OP_MAP_SINGLE_PAGE);

	panthor_vm_unmap_range(fw_vm, hw_priv_gpu_va, aligned_hw_priv_elem_size);
}

static int panthor_am_fw_init_csg_set_iface(struct panthor_device *ptdev)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 input_gpu_va = glb_iface->control->csg_set_input_array_va;
	u64 array_size = ALIGN(glb_iface->control->group_num *
			       glb_iface->control->csg_set_input_array_elem_stride,
			       panthor_vm_page_size(fw_vm));
	u64 vm_map_flags = DRM_PANTHOR_VM_BIND_OP_MAP_READONLY |
			   DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
			   DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT |
			   DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
	struct panthor_kernel_bo *kbo = NULL;
	int ret;
	u32 bo_flags = ptdev->coherent ? DRM_PANTHOR_BO_WB_MMAP : 0;

	kbo = panthor_kernel_bo_create(ptdev, fw_vm,
				       array_size,
				       DRM_PANTHOR_BO_NO_MMAP | bo_flags,
				       0, vm_map_flags, input_gpu_va, "fw_csg_set_iface");
	if (IS_ERR(kbo)) {
		ret = PTR_ERR(kbo);
		return ret;
	}

	fw_iface->csg_set_kbo = kbo;
	return 0;
}

static void panthor_am_fw_free_csg_set_iface(struct panthor_device *ptdev)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;

	if (!fw_iface->csg_set_kbo)
		return;

	panthor_kernel_bo_destroy(fw_iface->csg_set_kbo);
	fw_iface->csg_set_kbo = NULL;
}

static int panthor_am_fw_init_csg_set_priv(struct panthor_device *ptdev)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 priv_gpu_va = glb_iface->control->csg_set_priv_array_va;
	struct panthor_kernel_bo *kbo = NULL;
	int ret;

	/* Allocate memory for a single CSG_SET as currently all CSGs are grouped in set 0 */
	kbo = panthor_kernel_bo_create(ptdev, fw_vm,
				       ALIGN(glb_iface->control->csg_set_priv_array_elem_size,
					     panthor_vm_page_size(fw_vm)),
				       DRM_PANTHOR_BO_NO_MMAP,
				       0, DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
				       priv_gpu_va, "fw_csg_set_priv");
	if (IS_ERR(kbo)) {
		ret = PTR_ERR(kbo);
		return ret;
	}

	fw_iface->csg_set_priv_kbo = kbo;
	return 0;
}

static void panthor_am_fw_free_csg_set_priv(struct panthor_device *ptdev)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;

	if (!fw_iface->csg_set_priv_kbo)
		return;

	panthor_kernel_bo_destroy(fw_iface->csg_set_priv_kbo);
	fw_iface->csg_set_priv_kbo = NULL;
}

static u32 panthor_am_fw_get_csg_user_input_alloc_size(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	return ALIGN(glb_iface->control->csg_user_input_array_elem_size, PAGE_SIZE);
}

struct panthor_kernel_bo *
panthor_am_fw_alloc_csg_iface_mem(struct panthor_device *ptdev)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 aligned_inp_elem_size = get_csg_array_elem_size(ptdev, csg_cs_input);
	u64 aligned_out_elem_size = get_csg_array_elem_size(ptdev, csg_cs_output);
	u32 bo_flags = ptdev->coherent ? DRM_PANTHOR_BO_WB_MMAP : 0;

	return panthor_kernel_bo_create(ptdev, fw_vm,
					aligned_inp_elem_size + aligned_out_elem_size,
					DRM_PANTHOR_BO_NO_MMAP | bo_flags,
					DRM_PANTHOR_KBO_SKIP_GPU_MAP,
					0, 0, "fw_csg_iface");
}

int panthor_am_fw_map_csg_iface_mem(struct panthor_device *ptdev,
				    struct panthor_kernel_bo *kbo, u32 csg_slot)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 input_gpu_va = get_csg_array_gpu_va(ptdev, csg_cs_input, csg_slot);
	u64 output_gpu_va = get_csg_array_gpu_va(ptdev, csg_cs_output, csg_slot);
	u64 aligned_inp_elem_size = get_csg_array_elem_size(ptdev, csg_cs_input);
	u64 aligned_out_elem_size = get_csg_array_elem_size(ptdev, csg_cs_output);
	u64 vm_map_flags = DRM_PANTHOR_VM_BIND_OP_MAP_READONLY |
			   DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
			   DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT |
			   DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;
	struct iosys_map map;
	int ret;

	ret = panthor_vm_map_bo_range(fw_vm, to_panthor_bo(kbo->obj), 0,
				      aligned_inp_elem_size, input_gpu_va,
				      vm_map_flags);
	if (ret)
		return ret;

	ret = panthor_vm_map_bo_range(fw_vm, to_panthor_bo(kbo->obj),
				      aligned_inp_elem_size,
				      aligned_out_elem_size,
				      output_gpu_va,
				      vm_map_flags & ~DRM_PANTHOR_VM_BIND_OP_MAP_READONLY);
	if (ret)
		goto unmap_inp_iface;

	/* Using drm_gem_vmap() directly here instead of panthor_kernel_bo_vmap(),
	 * as the kernel mapping of CSG interface memory could be needed even after
	 * the call to panthor_kernel_bo_destroy().
	 * Both GPU and CPU mapping of the CSG interface memory can only be removed
	 * after FW has acknowledged the terminate request, but the group owning that
	 * memory and the corresponding kernel BO can be destroyed without waiting for
	 * the acknowledgment if FW is in suspend state.
	 */
	ret = drm_gem_vmap(kbo->obj, &map);
	if (ret)
		goto unmap_out_iface;

	fw_iface->csgs[csg_slot].input = map.vaddr;
	fw_iface->csgs[csg_slot].output = map.vaddr + aligned_inp_elem_size;
	fw_iface->csgs[csg_slot].obj = kbo->obj;
	return 0;

unmap_out_iface:
	panthor_vm_unmap_range(fw_vm, output_gpu_va, aligned_out_elem_size);
unmap_inp_iface:
	panthor_vm_unmap_range(fw_vm, input_gpu_va, aligned_inp_elem_size);
	return ret;
}

void panthor_am_fw_unmap_csg_iface_mem(struct panthor_device *ptdev, u32 csg_slot)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 input_gpu_va = get_csg_array_gpu_va(ptdev, csg_cs_input, csg_slot);
	u64 output_gpu_va = get_csg_array_gpu_va(ptdev, csg_cs_output, csg_slot);
	u64 aligned_inp_elem_size = get_csg_array_elem_size(ptdev, csg_cs_input);
	u64 aligned_out_elem_size = get_csg_array_elem_size(ptdev, csg_cs_output);
	struct iosys_map map = IOSYS_MAP_INIT_VADDR(fw_iface->csgs[csg_slot].input);

	drm_gem_vunmap(fw_iface->csgs[csg_slot].obj, &map);
	panthor_vm_unmap_range(fw_vm, output_gpu_va, aligned_out_elem_size);
	panthor_vm_unmap_range(fw_vm, input_gpu_va, aligned_inp_elem_size);

	fw_iface->csgs[csg_slot].input = NULL;
	fw_iface->csgs[csg_slot].output = NULL;
	fw_iface->csgs[csg_slot].obj = NULL;
}

struct panthor_kernel_bo *
panthor_am_fw_alloc_csg_user_io_mem(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	struct panthor_kernel_bo *mem;
	int ret;
	u32 input_alloc_size = ALIGN(glb_iface->control->csg_user_input_array_elem_size, PAGE_SIZE);
	u32 output_alloc_size =
		ALIGN(glb_iface->control->csg_user_output_array_elem_size, PAGE_SIZE);
	u32 bo_flags = ptdev->coherent ? DRM_PANTHOR_BO_WB_MMAP : 0;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "alloc_ringbuf_ifaces");

	mem = panthor_kernel_bo_create(ptdev, fw_vm, input_alloc_size + output_alloc_size, bo_flags,
				       DRM_PANTHOR_KBO_SKIP_GPU_MAP, 0, 0, "fw_io");
	if (IS_ERR(mem))
		return mem;

	ret = panthor_kernel_bo_vmap(mem);
	if (ret) {
		panthor_kernel_bo_destroy(mem);
		return ERR_PTR(ret);
	}

	return mem;
}

int panthor_am_fw_map_csg_user_io_mem(struct panthor_device *ptdev,
				   struct panthor_kernel_bo *kbo, u32 csg_slot)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 input_gpu_va = get_csg_array_gpu_va(ptdev, csg_user_input, csg_slot);
	u64 output_gpu_va = get_csg_array_gpu_va(ptdev, csg_user_output, csg_slot);
	u32 input_alloc_size = ALIGN(glb_iface->control->csg_user_input_array_elem_size, PAGE_SIZE);
	u64 vm_input_page_size = get_csg_array_elem_size(ptdev, csg_user_input);
	u64 vm_output_page_size = get_csg_array_elem_size(ptdev, csg_user_output);
	int ret;

	ret = panthor_vm_map_bo_range(fw_vm, to_panthor_bo(kbo->obj),
				      0,
				      vm_input_page_size,
				      input_gpu_va,
				      DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
				      DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
				      DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT |
				      DRM_PANTHOR_VM_BIND_OP_MAP_READONLY);
	if (ret)
		return ret;

	ret = panthor_vm_map_bo_range(fw_vm, to_panthor_bo(kbo->obj),
				      input_alloc_size,
				      vm_output_page_size,
				      output_gpu_va,
				      DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
				      DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
				      DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT);
	if (ret)
		goto unmap_input;

	return 0;

unmap_input:
	panthor_vm_unmap_range(fw_vm, input_gpu_va, vm_input_page_size);
	return ret;
}

void panthor_am_fw_unmap_csg_user_io_mem(struct panthor_device *ptdev,
				      struct panthor_kernel_bo *kbo, u32 csg_slot)
{
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 input_gpu_va = get_csg_array_gpu_va(ptdev, csg_user_input, csg_slot);
	u64 output_gpu_va = get_csg_array_gpu_va(ptdev, csg_user_output, csg_slot);
	u64 vm_input_page_size = get_csg_array_elem_size(ptdev, csg_user_input);
	u64 vm_output_page_size = get_csg_array_elem_size(ptdev, csg_user_output);

	panthor_vm_unmap_range(fw_vm, input_gpu_va, vm_input_page_size);
	panthor_vm_unmap_range(fw_vm, output_gpu_va, vm_output_page_size);
}

/**
 * panthor_am_fw_alloc_ctx_priv_mem() - Allocate memory for CTX_PRIV block.
 * @ptdev: Device.
 *
 * Return: A valid pointer in case of success, an ERR_PTR() otherwise.
 */
static struct panthor_kernel_bo *
panthor_am_fw_alloc_ctx_priv_mem(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 aligned_size =
		ALIGN(glb_iface->control->glb_ctx_priv_array_elem_size,
		      panthor_vm_page_size(fw_vm));

	return panthor_kernel_bo_create(ptdev, fw_vm, aligned_size,
					DRM_PANTHOR_BO_NO_MMAP,
					DRM_PANTHOR_KBO_SKIP_GPU_MAP,
					0,
					0, "fw_ctx_priv");
}

static int panthor_fw_map_ctx_priv_mem(struct panthor_device *ptdev, struct panthor_vm *vm)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 gpu_va = glb_iface->control->glb_ctx_priv_array_va +
		     (panthor_vm_as(vm) * glb_iface->control->glb_ctx_priv_array_elem_stride);
	u64 aligned_size =
		ALIGN(glb_iface->control->glb_ctx_priv_array_elem_size,
		      panthor_vm_page_size(fw_vm));
	struct panthor_kernel_bo *ctx_priv_kbo = panthor_vm_ctx_priv_kbo(vm);

	if (!ctx_priv_kbo)
		return -EINVAL;

	return panthor_vm_map_bo_range(fw_vm, to_panthor_bo(ctx_priv_kbo->obj),
			0,
			aligned_size,
			gpu_va,
			DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC);
}

static void
panthor_fw_unmap_ctx_priv_mem(struct panthor_device *ptdev, struct panthor_vm *vm, int as_id)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 gpu_va = glb_iface->control->glb_ctx_priv_array_va +
		     (as_id * glb_iface->control->glb_ctx_priv_array_elem_stride);
	u64 aligned_size =
			ALIGN(glb_iface->control->glb_ctx_priv_array_elem_size,
			      panthor_vm_page_size(fw_vm));
	struct panthor_kernel_bo *ctx_priv_kbo = panthor_vm_ctx_priv_kbo(vm);

	if (!ctx_priv_kbo)
		return;

	panthor_vm_map_bo_range(fw_vm,
				  to_panthor_bo(ptdev->fw->dummy_csg_priv_kbo->obj),
				  0,
				  aligned_size,
				  gpu_va,
				  DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
				  DRM_PANTHOR_VM_BIND_OP_MAP_READONLY |
				  DRM_PANTHOR_VM_BIND_OP_MAP_SINGLE_PAGE);
}

/**
 * panthor_am_fw_alloc_ctx_input_mem() - Allocate memory for CTX_INPUT_BLOCK.
 * @ptdev: Device.
 *
 * Return: A valid pointer in case of success, an ERR_PTR() otherwise.
 */
static struct panthor_kernel_bo *
panthor_am_fw_alloc_ctx_input_mem(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	struct panthor_kernel_bo *mem;
	u64 aligned_size =
		ALIGN(glb_iface->control->glb_ctx_input_array_elem_size,
		      panthor_vm_page_size(fw_vm));
	int ret;
	u32 bo_flags = ptdev->coherent ? DRM_PANTHOR_BO_WB_MMAP : 0;

	mem = panthor_kernel_bo_create(ptdev, fw_vm, aligned_size,
					DRM_PANTHOR_BO_NO_MMAP | bo_flags,
					DRM_PANTHOR_KBO_SKIP_GPU_MAP,
					0,
					0, "fw_ctx_input");
	if (IS_ERR(mem))
		return mem;

	ret = panthor_kernel_bo_vmap(mem);
	if (ret) {
		panthor_kernel_bo_destroy(mem);
		return ERR_PTR(ret);
	}

	return mem;
}

static int panthor_fw_map_ctx_input_mem(struct panthor_device *ptdev, struct panthor_vm *vm)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 gpu_va = glb_iface->control->glb_ctx_input_array_va +
		     (panthor_vm_as(vm) * glb_iface->control->glb_ctx_input_array_elem_stride);

	u64 aligned_size =
		ALIGN(glb_iface->control->glb_ctx_input_array_elem_size,
		      panthor_vm_page_size(fw_vm));
	struct panthor_kernel_bo *ctx_input_kbo = panthor_vm_ctx_input_kbo(vm);

	if (!ctx_input_kbo)
		return -EINVAL;

	return panthor_vm_map_bo_range(fw_vm,
				       to_panthor_bo(ctx_input_kbo->obj),
				       0,
				       aligned_size,
				       gpu_va,
				       DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
				       DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
				       DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT |
				       DRM_PANTHOR_VM_BIND_OP_MAP_READONLY);
}

static void
panthor_fw_unmap_ctx_input_mem(struct panthor_device *ptdev, struct panthor_vm *vm, int as_id)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u64 gpu_va = glb_iface->control->glb_ctx_input_array_va +
		     (as_id * glb_iface->control->glb_ctx_input_array_elem_stride);
	u64 aligned_size =
			ALIGN(glb_iface->control->glb_ctx_input_array_elem_size,
			      panthor_vm_page_size(fw_vm));

	panthor_vm_unmap_range(fw_vm, gpu_va, aligned_size);
}

/**
 * panthor_fw_map_csg_ctx_mem() - Map FW context memory into FW VM.
 * @ptdev: Device.
 * @vm: VM to map the memory for.
 */
int panthor_fw_map_csg_ctx_mem(struct panthor_device *ptdev, struct panthor_vm *vm)
{
	int ret;

	ret = panthor_fw_map_ctx_input_mem(ptdev, vm);
	if (ret)
		return ret;

	ret = panthor_fw_map_ctx_priv_mem(ptdev, vm);
	if (ret)
		panthor_fw_unmap_ctx_input_mem(ptdev, vm, panthor_vm_as(vm));

	return ret;
}

/**
 * panthor_fw_unmap_csg_ctx_mem() - Unmap FW context memory from FW VM.
 * @ptdev: Device.
 * @vm: VM to unmap the memory for.
 * @as_id: FW context ID to unmap the memory for.
 */
void panthor_fw_unmap_csg_ctx_mem(struct panthor_device *ptdev, struct panthor_vm *vm, int as_id)
{
	panthor_fw_unmap_ctx_priv_mem(ptdev, vm, as_id);
	panthor_fw_unmap_ctx_input_mem(ptdev, vm, as_id);
}

static void panthor_am_fw_update_sync_buf_entry_in_ctx_input_iface(
							 struct panthor_kernel_bo *ctx_input_kbo,
							 u32 index, u64 val)
{
	struct panthor_fw_glb_ctx_input_iface *ctx_input_iface = ctx_input_kbo->kmap;

	ctx_input_iface->sync_buf[index] = val;
}

static void panthor_am_fw_update_sync_pages_cnt_in_ctx_input_iface(
							 struct panthor_kernel_bo *ctx_input_kbo,
							 u32 count)
{
	struct panthor_fw_glb_ctx_input_iface *ctx_input_iface = ctx_input_kbo->kmap;

	ctx_input_iface->sync_pages_cnt = count;
}


static int panthor_reserve_va_space_for_csg_array(struct panthor_device *ptdev,
						  u64 gpu_va, u64 size,
						  struct drm_mm_node *va_node,
						  bool is_protected)
{
	if (panthor_get_fw_image_section(ptdev, gpu_va, size, is_protected))
		return panthor_vm_alloc_va(panthor_fw_vm(ptdev), gpu_va, size, va_node);

	return -EINVAL;
}

#define reserve_va_space_for_csg_array(csg_array_name, is_protected)		   \
	do {									   \
		if (!glb_iface->control->csg_array_name ## _array_elem_stride ||   \
		    glb_iface->control->csg_array_name ## _array_elem_stride %     \
				panthor_vm_page_size(ptdev->fw->vm))               \
			return -EINVAL;                                            \
		ret = panthor_reserve_va_space_for_csg_array(ptdev,                \
			glb_iface->control->csg_array_name ## _array_va,           \
			glb_iface->control->csg_array_name ## _array_elem_stride * \
				glb_iface->control->group_num,                     \
			&fw_iface->csg_array_name ## _array_va_node,        \
			is_protected);                                             \
		if (ret) {                                                         \
			drm_err(&ptdev->base,                                      \
				"Failed to reserve VA space for %s array",         \
				#csg_array_name);                                  \
			return ret;                                                \
		}								   \
	} while (0)

#define free_va_space_for_csg_array(csg_array_name)                     \
	do {								\
		if (drm_mm_node_allocated(&fw_iface->csg_array_name ## _array_va_node)) \
			panthor_vm_free_va(panthor_fw_vm(ptdev),			       \
					   &fw_iface->csg_array_name ## _array_va_node);\
	} while (0)

static int panthor_init_glb_user_output_block(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_fw_section *section;
	const u32 va = glb_iface->control->user_output_va;
	const u32 size = glb_iface->control->user_output_size;
	u32 page_index;
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	u32 vm_page_size = panthor_vm_page_size(fw_vm);
	struct panthor_kernel_bo *glb_user_output_kbo;
	struct drm_gem_object *obj;
	int ret = 0;

	/* Check if GPU VA isn't aligned to GPU page size */
	if (!IS_ALIGNED(va, vm_page_size)) {
		drm_err(&ptdev->base, "Invalid global user output VA");
		return -EINVAL;
	}

	section = panthor_get_fw_image_section(ptdev, va, size, false);
	if (!section) {
		drm_err(&ptdev->base, "No section covering global user output VA");
		return -EINVAL;
	}

	if (drm_WARN_ON(&ptdev->base, !to_panthor_bo(section->mem->obj)->backing.pages))
		return -EINVAL;

	/* Check if GPU VA isn't aligned to CPU page size */
	if (!IS_ALIGNED(va, PAGE_SIZE)) {
		u32 bo_flags = ptdev->coherent ? DRM_PANTHOR_BO_WB_MMAP : 0;

		glb_user_output_kbo = panthor_kernel_bo_create(ptdev, fw_vm, size,
							       DRM_PANTHOR_BO_NO_MMAP | bo_flags,
							       DRM_PANTHOR_KBO_SKIP_GPU_MAP, 0, 0,
							       "fw_glb_user_output");
		if (IS_ERR(glb_user_output_kbo)) {
			drm_err(&ptdev->base, "Failed to create GLB_USER_OUTPUT kbo");
			return PTR_ERR(glb_user_output_kbo);
		}

		ret = panthor_vm_map_bo_range(
			panthor_fw_vm(ptdev), to_panthor_bo(glb_user_output_kbo->obj), 0,
			ALIGN(size, vm_page_size), va,
			DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
			DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
			DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT);
		if (ret) {
			drm_err(&ptdev->base, "Failed to map GLB_USER_OUTPUT kbo");
			panthor_kernel_bo_destroy(glb_user_output_kbo);
			return ret;
		}

		ptdev->fw->glb_user_output_block_kbo = glb_user_output_kbo;
		page_index = 0;
		panthor_kernel_bo_vmap(glb_user_output_kbo);
	} else {
		glb_user_output_kbo = section->mem;
		page_index = (va - panthor_kernel_bo_gpuva(section->mem)) >> PAGE_SHIFT;
		if (!glb_user_output_kbo->kmap)
			panthor_kernel_bo_vmap(glb_user_output_kbo);
	}
	obj = glb_user_output_kbo->obj;
	ptdev->fw->glb_user_output_block_page = to_panthor_bo(obj)->backing.pages[page_index];
	ptdev->fw->glb_user_output_block_addr =
		glb_user_output_kbo->kmap + (page_index << PAGE_SHIFT);

	return 0;
}

static int panthor_reserve_va_space_for_csg_arrays(struct panthor_device *ptdev)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	int ret;

	reserve_va_space_for_csg_array(csg_cs_input, false);
	reserve_va_space_for_csg_array(csg_cs_output, false);
	reserve_va_space_for_csg_array(csg_user_input, false);
	reserve_va_space_for_csg_array(csg_user_output, false);
	reserve_va_space_for_csg_array(csg_priv_buf, false);
	reserve_va_space_for_csg_array(csg_priv_hw_buf, false);

	if (ptdev->protm.heap) {
		reserve_va_space_for_csg_array(csg_protm_priv_buf, true);
		reserve_va_space_for_csg_array(csg_protm_priv_hw_buf, true);
	}

	reserve_va_space_for_csg_array(glb_ctx_input, false);
	reserve_va_space_for_csg_array(glb_ctx_priv, false);

	return 0;
}

static void panthor_free_va_space_for_csg_arrays(struct panthor_device *ptdev)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;

	free_va_space_for_csg_array(csg_cs_input);
	free_va_space_for_csg_array(csg_cs_output);
	free_va_space_for_csg_array(csg_user_input);
	free_va_space_for_csg_array(csg_user_output);
	free_va_space_for_csg_array(csg_priv_buf);
	free_va_space_for_csg_array(csg_priv_hw_buf);
	if (ptdev->protm.heap) {
		free_va_space_for_csg_array(csg_protm_priv_buf);
		free_va_space_for_csg_array(csg_protm_priv_hw_buf);
	}

	free_va_space_for_csg_array(glb_ctx_input);
	free_va_space_for_csg_array(glb_ctx_priv);
}

static u32 panthor_get_instr_features(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	return glb_iface->control->instr_features;
}

static int panthor_am_fw_init_ifaces(struct panthor_device *ptdev)
{
	struct panthor_am_fw_iface *fw_iface = (struct panthor_am_fw_iface *)ptdev->fw->iface;
	struct panthor_am_fw_global_iface *glb_iface;
	int ret;

	if (!ptdev->fw->shared_section->mem->kmap) {
		drm_err(&ptdev->base, "FW shared section is not mapped");
		return -EINVAL;
	}

	fw_iface = drmm_kzalloc(&ptdev->base, sizeof(*fw_iface), GFP_KERNEL);
	ptdev->fw->iface = fw_iface;
	glb_iface = &fw_iface->global;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "init_cs_iface");
	spin_lock_init(&ptdev->fw_glb_iface_lock);
	mutex_init(&glb_iface->input_idle_timer.lock);
	glb_iface->input_idle_timer.enabled = false;

	glb_iface->progress_timer_kcycles = PROGRESS_TIMEOUT_KCYCLES;
	glb_iface->pwroff_timer_us = PWROFF_HYSTERESIS_US;
	glb_iface->rotation_timer_us = CSG_ROTATION_TIMEOUT_BASE_US;
	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_SOI))
		glb_iface->input_idle_timer.value_ns = IDLE_HYSTERESIS_WITH_SOI_NS;
	else
		glb_iface->input_idle_timer.value_ns = IDLE_HYSTERESIS_NS;
	glb_iface->control = ptdev->fw->shared_section->mem->kmap;

	if (!glb_iface->control->version) {
		drm_err(&ptdev->base, "Firmware version is 0. Firmware may have failed to boot");
		return -EINVAL;
	}

	glb_iface->input = panthor_get_glb_iface_cpu_addr(ptdev,
							  glb_iface->control->input_va,
							  glb_iface->control->input_size);
	glb_iface->output = panthor_get_glb_iface_cpu_addr(ptdev,
							   glb_iface->control->output_va,
							   glb_iface->control->output_size);
	if (!glb_iface->input || !glb_iface->output) {
		drm_err(&ptdev->base, "Invalid global control interface input/output VA");
		return -EINVAL;
	}

	ret = panthor_init_glb_user_output_block(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Failed to initialize global user output block");
		return ret;
	}

	if (!CSF_IFACE_VERSION_COMPAT(glb_iface->control->version) ||
		CSF_IFACE_VERSION_FW_TYPE(glb_iface->control->version) != AM_FW) {
		drm_err(&ptdev->base, "Incompatible FW image");
		return -EINVAL;
	}

	if (glb_iface->control->group_num > MAX_CSGS ||
	    glb_iface->control->group_num < MIN_CSGS) {
		drm_err(&ptdev->base, "Invalid number of command stream groups");
		return -EINVAL;
	}

	ret = panthor_reserve_va_space_for_csg_arrays(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Failed to reserve VA space for CSG arrays");
		return ret;
	}

	spin_lock_init(&ptdev->fw_cs_iface_lock);

	fw_iface->csgs = drmm_kcalloc(&ptdev->base,
				      glb_iface->control->group_num,
				      sizeof(*fw_iface->csgs),
				      GFP_KERNEL);
	if (!fw_iface->csgs) {
		ret = -ENOMEM;
		goto out_free_va_space_for_csg_arrays;
	}

	ret = panthor_am_fw_init_csg_set_iface(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Failed to initialize CSG set interface");
		goto out_free_va_space_for_csg_arrays;
	}

	ret = panthor_am_fw_init_csg_set_priv(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Failed to initialize CSG set priv block");
		goto out_free_csg_set_iface;
	}

	ptdev->csif_info.cs_reg_count = CS_FEATURES_WORK_REGS(glb_iface->control->cs_features);
	ptdev->csif_info.unpreserved_cs_reg_count = CSF_UNPRESERVED_REG_COUNT;

	ptdev->instr_info.trace_max_event_size_log2 = GLB_INSTR_FEATURES_EVENT_SIZE_MAX(
		glb_iface->control->instr_features);
	ptdev->instr_info.trace_write_idx_update_rate = GLB_INSTR_FEATURES_OFFSET_UPDATE_RATE(
		glb_iface->control->instr_features);

	drm_info(&ptdev->base, "CSF FW using interface v%lld.%lld.%lld.%lld, Features %#x Instrumentation features %#x",
		 CSF_IFACE_VERSION_FW_TYPE(glb_iface->control->version),
		 CSF_IFACE_VERSION_MAJOR(glb_iface->control->version),
		 CSF_IFACE_VERSION_MINOR(glb_iface->control->version),
		 CSF_IFACE_VERSION_PATCH(glb_iface->control->version),
		 glb_iface->control->features,
		 panthor_get_instr_features(ptdev));

	return 0;

out_free_csg_set_iface:
	panthor_am_fw_free_csg_set_iface(ptdev);

out_free_va_space_for_csg_arrays:
	panthor_free_va_space_for_csg_arrays(ptdev);

	return ret;
}

static void disable_idle_timer_locked(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	lockdep_assert_held(&glb_iface->input_idle_timer.lock);

	/* Early return if disabling request has already disabled */
	if (!glb_iface->input_idle_timer.enabled)
		return;

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, 0, GLB_IDLE_ENABLE);
	glb_iface->input->idle_timer_config &= ~GLB_IDLE_TIMER_CFG_SOI_YOI;
	glb_iface->input_idle_timer.enabled = false;
	if (panthor_has_gpu_access(ptdev))
		gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	trace_panthor_device_generic_state(ptdev, "fw", "disable_idle_timer");
}

void panthor_fw_disable_idle_timer(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	guard(mutex)(&glb_iface->input_idle_timer.lock);
	disable_idle_timer_locked(ptdev);
}

static void enable_idle_timer_locked(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	lockdep_assert_held(&glb_iface->input_idle_timer.lock);

	/* Early return if enabling request has already sent */
	if (glb_iface->input_idle_timer.enabled)
		return;

	/* GLB_IDLE_TIMER_CONIFIG can be updated when GPU idle timer is disabled
	 * and it will be in effect after the idle timer is reenabled.
	 * SLEEP_ON_IDLE will be configured with reenabling GPU idle timer.
	 */
	glb_iface->input->idle_timer_config = panthor_am_fw_get_idle_timer_config(ptdev);
	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
			       GLB_IDLE_ENABLE, GLB_IDLE_ENABLE);
	glb_iface->input_idle_timer.enabled = true;
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	if ((glb_iface->input->idle_timer_config & GLB_IDLE_TIMER_CFG_SOI_YOI) ==
	     GLB_IDLE_TIMER_CFG_SOI_YOI)
		trace_panthor_device_generic_state(ptdev, "fw", "enable_idle_timer with soi yoi");
	else if (glb_iface->input->idle_timer_config & GLB_IDLE_TIMER_CFG_SLEEP_ON_IDLE)
		trace_panthor_device_generic_state(ptdev, "fw", "enable_idle_timer with soi");
	else if (glb_iface->input->idle_timer_config & GLB_IDLE_TIMER_CFG_YIELD_ON_IDLE)
		trace_panthor_device_generic_state(ptdev, "fw", "enable_idle_timer with yoi");
	else
		trace_panthor_device_generic_state(ptdev, "fw", "enable_idle_timer wo soi yoi");
}

void panthor_fw_enable_idle_timer(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	guard(mutex)(&glb_iface->input_idle_timer.lock);

	enable_idle_timer_locked(ptdev);
}

bool panthor_fw_gpu_is_in_sleep(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	bool sleep = false;

	if (!panthor_has_gpu_access(ptdev)) {
		trace_panthor_device_generic_state(ptdev, "fw",
			"fw_gpu_is_in_sleep return early due to closed AW");
		return false;
	}

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_SOI))
		sleep = (GLB_STATE_GET(glb_iface->output->ack) == GLB_STATE_SLEEP);

	return sleep;
}

static int panthor_am_fw_glb_iface_input_idle_timer_set_ns(struct panthor_device *ptdev,
							   u64 value_ns)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	int cookie;

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return -EBUSY;

	mutex_lock(&glb_iface->input_idle_timer.lock);

	glb_iface->input_idle_timer.value_ns = value_ns;
	glb_iface->input->idle_timer = panthor_am_fw_conv_timeout(ptdev, value_ns);
	glb_iface->input->idle_timer_config = panthor_am_fw_get_idle_timer_config(ptdev);

	/* Try to apply the new IDLE timer config only if device is in active state,
	 * otherwise the new config will be applied automatically whenever device
	 * becomes active and the scheduler tick runs.
	 */
	if (pm_runtime_get_if_in_use(ptdev->base.dev) > 0) {
		/* If DB notification is disabled then that indicates device
		 * has become idle. The new config will be applied automatically
		 * whenever MCU is woken up and the scheduler tick runs.
		 */
		if (!panthor_gpu_db_disabled(ptdev)) {
			u32 acked;

			/* First wait for any pending enable/disable request to complete.
			 * There may not be any pending request for the timer disable
			 * because of the 2 checks about device state and DB notification.
			 */
			if (panthor_fw_glb_wait_acks_with_condition(ptdev, GLB_IDLE_ENABLE,
								    &acked, FW_REQ_TIMEOUT_MS,
								    panthor_gpu_db_disabled)) {
				drm_err(&ptdev->base, "Wait for GLB_IDLE %s failed",
				    str_enable_disable(glb_iface->input->req & GLB_IDLE_ENABLE));
				panthor_device_schedule_reset(ptdev);
				goto drop_rpm_ref;
			}

			/* If DB notification is disabled, then let the new config get applied
			 * automatically later on whenever the scheduler tick runs.
			 */
			if (panthor_gpu_db_disabled(ptdev))
				goto drop_rpm_ref;

			disable_idle_timer_locked(ptdev);
			if (panthor_fw_glb_wait_acks_with_condition(ptdev, GLB_IDLE_ENABLE,
								    &acked, FW_REQ_TIMEOUT_MS,
								    panthor_gpu_db_disabled)) {
				drm_err(&ptdev->base, "Wait for GLB_IDLE disable failed");
				panthor_device_schedule_reset(ptdev);
				goto drop_rpm_ref;
			}

			/* Finally send the request to re-enable the idle timer only
			 * if DB notification is still enabled, otherwise the request
			 * will be sent whenever the scheduler tick runs.
			 */
			if (!panthor_gpu_db_disabled(ptdev))
				enable_idle_timer_locked(ptdev);
		}
drop_rpm_ref:
		pm_runtime_put_autosuspend(ptdev->base.dev);
	}

	mutex_unlock(&glb_iface->input_idle_timer.lock);

	drm_dev_exit(cookie);

	return 0;
}

/* panthor_am_fw_update_glb_pwroff_timer() - Update poweroff timer value in
 *					     global interface and notify MCU.
 * @ptdev: Device.
 * @timer_us: Poweroff timer value in microseconds. If 0 is passed, timer will be disabled
 *
 * Return: 0 in case of success, negative error code otherwise.
 */
int panthor_am_fw_update_glb_pwroff_timer(struct panthor_device *ptdev, u64 timer_us)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u32 acked;

	glb_iface->input->poweroff_timer =
		timer_us ? panthor_am_fw_conv_timeout(ptdev, timer_us * NSEC_PER_USEC) : 0;
	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface,
		req, ack, GLB_CFG_POWEROFF_TIMER);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	return panthor_am_fw_glb_wait_acks(ptdev,
		GLB_CFG_POWEROFF_TIMER, &acked, FW_REQ_TIMEOUT_MS);
}

int panthor_am_fw_set_glb_pwroff_timer_for_delegation(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	int ret;

	/* Notify MCU that it will control the power domains */
	ret = panthor_am_fw_update_glb_pwroff_timer(ptdev, glb_iface->pwroff_timer_us);
	if (ret)
		drm_err(&ptdev->base, "Poweroff timer set for delegation timedout");

	return ret;
}

int panthor_am_fw_set_glb_pwroff_timer_for_retraction(struct panthor_device *ptdev)
{
	int ret;

	/* Notify MCU that host will control the power domains */
	ret = panthor_am_fw_update_glb_pwroff_timer(ptdev, 0);
	if (ret)
		drm_err(&ptdev->base, "Poweroff timer set for retraction timedout");

	return ret;
}

static void panthor_am_fw_init_global_iface(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u32 pwroff_time;
	bool always_on = ptdev->always_on;
	bool pwr_control_delegated = ptdev->pwr_control_delegated;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "init_global_iface");

	/* Enable all cores. */
	glb_iface->input->core_en_mask = panthor_hw_get_shader_present(ptdev);

	/* Setup timers. */
	pwroff_time = always_on ? 0 :
		panthor_am_fw_conv_timeout(ptdev, glb_iface->pwroff_timer_us * NSEC_PER_USEC);
	glb_iface->input->poweroff_timer = pwroff_time;
	glb_iface->input->progress_timer = glb_iface->progress_timer_kcycles;
	glb_iface->input->idle_timer =
		panthor_am_fw_conv_timeout(ptdev, glb_iface->input_idle_timer.value_ns);
	glb_iface->input->idle_timer_config = panthor_am_fw_get_idle_timer_config(ptdev);
	glb_iface->input->empty_config = panthor_am_fw_get_empty_config(ptdev);
	glb_iface->input->csg_rotation_timer =
		panthor_am_fw_conv_timeout(ptdev, glb_iface->rotation_timer_us * NSEC_PER_USEC);

	/* Enable interrupts we care about.
	 *
	 * GLB_PROTM_ENTER and GLB_PROTM_EXIT interrupts are only
	 * relevant if a protected memory heap is present.
	 */
	glb_iface->input->ack_irq_mask = GLB_CFG_ALLOC_EN |
					 GLB_PING |
					 GLB_CFG_PROGRESS_TIMER |
					 GLB_CFG_POWEROFF_TIMER |
					 GLB_PERFCNT_ENABLE |
					 GLB_IDLE_ENABLE |
					 GLB_IDLE |
					 GLB_EMPTY_REPORTING_EN |
					 GLB_FATAL |
					 GLB_STATE_MASK |
					 GLB_FWCFG_UPDATE |
					 (ptdev->protm.heap ?
					 (GLB_PROTM_ENTER | GLB_PROTM_EXIT) : 0);

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
			       GLB_CSG_ROTATION_ENABLE | GLB_EMPTY_REPORTING_EN | GLB_COUNTER_EN,
			       GLB_CSG_ROTATION_ENABLE | GLB_EMPTY_REPORTING_EN | GLB_COUNTER_EN);
	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack,
			       GLB_CFG_ALLOC_EN |
			       GLB_CFG_POWEROFF_TIMER |
			       GLB_CFG_PROGRESS_TIMER);

	if (panthor_yield_enabled(ptdev)) {
		glb_iface->input->ack_irq_mask |= GLB_YIELD_ENABLE;
		panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, GLB_YIELD_ENABLE,
				       GLB_YIELD_ENABLE);
	}

	/* Do power delegation if required. */
	if (!always_on && !pwr_control_delegated) {
		panthor_pwr_delegate_domains(ptdev);
		ptdev->pwr_control_delegated = true;
	}

	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	/* Do power retraction for always_on case. */
	if (always_on && pwr_control_delegated) {
		int ret;

		ret = panthor_am_fw_set_glb_pwroff_timer_for_retraction(ptdev);
		if (ret)
			return;

		ret = panthor_pwr_retract_domains(ptdev);
		if (ret) {
			drm_warn(&ptdev->base, "Unable to retract domains from MCU");
			return;
		}

		/* TODO: Remove once MIDHARC-6241 is implemented,
		 * as MCU will be responsible for powering on domains
		 */
		panthor_pwr_all_domains_power_on(ptdev);

		ptdev->pwr_control_delegated = false;
	}
}

static bool panthor_am_fw_glb_event_is_fatal(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface;
	u32 ack;

	glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	ack = READ_ONCE(glb_iface->output->ack);

	return (ack & GLB_FATAL);
}

bool panthor_am_fw_mcu_active(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	bool active;

	if (!panthor_has_gpu_access(ptdev))
		return false;

	active = gpu_read(ptdev, MCU_CTRL_REG(ptdev, MCU_STATUS)) != MCU_STATUS_HALT;
	active &= (GLB_STATE_GET(glb_iface->output->ack) == GLB_STATE_ACTIVE);

	return active;
}

static bool panthor_fw_mcu_status_halted(struct panthor_device *ptdev)
{
	if (!panthor_has_gpu_access(ptdev))
		return true;

	return gpu_read(ptdev, MCU_CTRL_REG(ptdev, MCU_STATUS)) == MCU_STATUS_HALT;
}

static bool panthor_am_fw_mcu_halted(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	bool halted = panthor_fw_mcu_status_halted(ptdev);

	halted &= (GLB_STATE_GET(glb_iface->output->ack) == GLB_STATE_GET(glb_iface->input->req));

	return halted;
}

static void panthor_am_fw_halt_mcu(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
				GLB_STATE(GLB_STATE_HALT), GLB_STATE_MASK);

	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	trace_panthor_device_generic_state(ptdev, "fw", "halted");
}

static void panthor_am_fw_mcu_set_active(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
				GLB_STATE(GLB_STATE_ACTIVE), GLB_STATE_MASK);
}


static int panthor_am_fw_wait_mcu_active(struct panthor_device *ptdev)
{
	bool active = false;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "wait_mcu_active");

	if (read_poll_timeout_atomic(panthor_am_fw_mcu_active,
				     active, active || !panthor_has_gpu_access(ptdev), 10,
				     MCU_STATUS_TIMEOUT_US, 0, ptdev)) {
		drm_WARN(&ptdev->base, true, "Timed out waiting for MCU to go active. MCU_STATUS:%s",
			 panthor_fw_mcu_status(ptdev));
		if (!panthor_has_gpu_access(ptdev))
			return -ENODEV;

		return -ETIMEDOUT;
	}

	return 0;
}

int panthor_fw_wait_mcu_status_halted(struct panthor_device *ptdev)
{
	bool halted = false;

	if (panthor_fw_is_hanging(ptdev))
		return -ETIMEDOUT;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "wait_mcu_status_halted");

	if (read_poll_timeout_atomic(panthor_fw_mcu_status_halted, halted, halted,
				     10, MCU_STATUS_TIMEOUT_US, 0, ptdev)) {
		drm_warn(&ptdev->base, "Timed out waiting for MCU_STATUS to halt. MCU_STATUS:%s",
			 panthor_fw_mcu_status(ptdev));
		panthor_device_schedule_reset(ptdev);
		return -ETIMEDOUT;
	}
	return 0;
}

static int panthor_am_fw_wait_mcu_halted(struct panthor_device *ptdev)
{
	bool halted = false;

	if (panthor_fw_is_hanging(ptdev))
		return -ETIMEDOUT;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "wait_mcu_halted");

	if (read_poll_timeout_atomic(panthor_am_fw_mcu_halted, halted, halted, 10,
				     MCU_STATUS_TIMEOUT_US, 0, ptdev)) {
		drm_warn(&ptdev->base, "Timed out waiting for MCU to halt. MCU_STATUS:%s",
			 panthor_fw_mcu_status(ptdev));
		return -ETIMEDOUT;
	}
	return 0;
}

void panthor_fw_wakeup_mcu_from_sleep(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	ptdev->hw->ops.l2_power_on(ptdev);

	panthor_mmu_wait_mcu_as_active_int(ptdev);

	if (WARN_ON(GLB_STATE_GET(glb_iface->input->req) != GLB_STATE_ACTIVE))
		drm_warn(&ptdev->base, "GLB_REQ.STATE:%lx", GLB_STATE_GET(glb_iface->input->req));

	panthor_gpu_disable_db_mirror_interrupt(ptdev);

	/* Disable idle timer before enabling doorbell interrupt in MCU
	 * to avoid a racing with pending doorbell request.
	 * Otherwise MCU FW might unexpectedly enter into SLEEP due to enabled idle timer.
	 */
	panthor_fw_disable_idle_timer(ptdev);

	panthor_gpu_enable_db(ptdev);

	if (panthor_am_fw_wait_mcu_active(ptdev)) {
		drm_err(&ptdev->base, "failed to wake up MCU from SLEEP");
		panthor_device_schedule_reset(ptdev);
	}
}

/**
 * panthor_am_fw_pre_reset() - Call before a reset.
 * @ptdev: Device.
 * @on_hang: true if the reset was triggered on a GPU hang.
 *
 * If the reset is not triggered on a hang, we try to gracefully halt the
 * MCU, so we can do a fast-reset when panthor_fw_post_reset() is called.
 */
static void panthor_am_fw_pre_reset(struct panthor_device *ptdev, bool on_hang)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	ptdev->fw->fast_reset = false;

	if (on_hang)
		return;

	if (GLB_STATE_GET(glb_iface->output->ack) != GLB_STATE_SUSPEND)
		drm_warn(&ptdev->base, "Unexpected GLB state");
	else if (!panthor_device_reset_is_pending(ptdev))
		ptdev->fw->fast_reset = true;
}

/**
 * panthor_am_fw_post_reset() - Call after a reset.
 * @ptdev: Device.
 *
 * Start the FW. If this is not a fast reset, all FW sections are reloaded to
 * make sure we can recover from a memory corruption.
 *
 * Return: 0 on success, error on failure.
 */
static void panthor_am_fw_post_reset(struct panthor_device *ptdev)
{
	panthor_sched_update_groups_state_on_reset(ptdev);
}

/**
 * panthor_fw_wait_acks_with_condition() - Variant of panthor_fw_wait_acks with condition check
 * @ptdev: Device.
 * @req_ptr: Pointer to the req register.
 * @ack_ptr: Pointer to the ack register.
 * @wq: Wait queue to use for the sleeping wait.
 * @req_mask: Mask of requests to wait for.
 * @acked: Pointer to field that's updated with the acked requests.
 * @timeout_ms: Timeout expressed in milliseconds. If it's zero do not wait.
 * @condition: function to check.
 *
 * This function returns 0 if *acked == req_mask or @condition is true.
 *
 * Return: 0 on success, -ETIMEDOUT otherwise.
 */
static int panthor_fw_wait_acks_with_condition(struct panthor_device *ptdev, const u32 *req_ptr,
				const u32 *ack_ptr, wait_queue_head_t *wq,
				u32 req_mask, u32 *acked,
				u32 timeout_ms, bool (*condition)(struct panthor_device *))
{
	u32 ack, req = READ_ONCE(*req_ptr) & req_mask;
	int ret;

	/* Busy wait for a few µsecs before falling back to a sleeping wait. */
	*acked = req_mask;
	ret = read_poll_timeout_atomic(READ_ONCE, ack,
				       ((ack & req_mask) == req) || condition(ptdev),
				       0, 10, 0,
				       *ack_ptr);
	if (!ret)
		return 0;

	if (panthor_fw_is_hanging(ptdev))
		goto timeout_exit;

	if (wait_event_timeout(*wq, ((READ_ONCE(*ack_ptr) & req_mask) == req) || condition(ptdev),
			       msecs_to_jiffies(timeout_ms)))
		return 0;

	/* Check one last time, in case we were not woken up for some reason. */
	ack = READ_ONCE(*ack_ptr);
	if (((ack & req_mask) == req) || condition(ptdev))
		return 0;

timeout_exit:
	*acked = ~(req ^ ack) & req_mask;
	return -ETIMEDOUT;
}

int panthor_am_fw_glb_wait_acks(struct panthor_device *ptdev,
			     u32 req_mask, u32 *acked,
			     u32 timeout_ms)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	trace_panthor_device_generic_work_guard(ptdev, "fw", "glb_wait_acks");

	/* GLB_HALT doesn't get acked through the FW interface. */
	if (drm_WARN_ON(&ptdev->base, req_mask & (~GLB_REQ_MASK | GLB_HALT)))
		return -EINVAL;

	return panthor_fw_wait_acks(ptdev, &glb_iface->input->req,
				    &glb_iface->output->ack,
				    req_mask, acked, timeout_ms, 0);
}

int panthor_fw_glb_wait_acks_with_condition(struct panthor_device *ptdev,
			     u32 req_mask, u32 *acked,
			     u32 timeout_ms, bool (*condition)(struct panthor_device *))
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	trace_panthor_device_generic_work_guard(ptdev, "fw", "glb_wait_acks_with_condition");

	/* GLB_HALT doesn't get acked through the FW interface. */
	if (drm_WARN_ON(&ptdev->base, req_mask & (~GLB_REQ_MASK | GLB_HALT)))
		return -EINVAL;

	return panthor_fw_wait_acks_with_condition(ptdev,
						   &glb_iface->input->req,
						   &glb_iface->output->ack,
						   &ptdev->fw->req_waitqueue,
						   req_mask, acked, timeout_ms,
						   condition);
}

/**
 * panthor_am_fw_csg_wait_acks() - Wait for command stream group requests to be acknowledged.
 * @ptdev: Device.
 * @csg_slot: CSG slot ID.
 * @req_mask: Mask of requests to wait for.
 * @acked: Pointer to field that's updated with the acked requests.
 * If the function returns 0, *acked == req_mask.
 * @timeout_ms: Timeout expressed in milliseconds.
 * @csg_suspend_id_bm: 0 or Suspending CSG id bit mask.
 *
 * Return: 0 on success, -ETIMEDOUT otherwise.
 */
int panthor_am_fw_csg_wait_acks(struct panthor_device *ptdev, u32 csg_slot,
			     u32 req_mask, u32 *acked, u32 timeout_ms, u32 csg_suspend_id_bm)
{
	struct panthor_am_fw_csg_iface *csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_slot);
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
 * panthor_am_fw_ring_csg_doorbells() - Ring command stream group doorbells.
 * @ptdev: Device.
 * @csg_id: Bitmask encoding the command stream group doorbells to ring.
 *
 * This function is toggling bits in the doorbell_req and ringing the
 * global doorbell. It doesn't require a user doorbell to be attached to
 * the group.
 */
void panthor_am_fw_ring_csg_doorbells(struct panthor_device *ptdev, u32 csg_id)
{
	panthor_am_fw_update_glb_page_for_csg_db(ptdev, csg_id);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
}

void panthor_am_fw_update_glb_page_for_csg_db(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u8 blk = csg_id >> 6;
	u8 within_blk = csg_id & 0x3f;

	panthor_fw_toggle_reqs64(ptdev->fw_glb_iface_lock, glb_iface,
			csg_db_req[blk], csg_db_ack[blk], 1ULL << within_blk);

	if ((glb_iface->input->csg_blk_db_req & (1ULL << blk)) ==
	    (glb_iface->output->csg_blk_db_ack & (1ULL << blk))) {
		panthor_fw_toggle_reqs64(ptdev->fw_glb_iface_lock, glb_iface,
					 csg_blk_db_req,
					 csg_blk_db_ack,
					 1ULL << blk);
	}
}

/**
 * panthor_am_fw_cancel_soi() - Cancel FW sleep-on-idle
 * @ptdev: Device.
 *
 * Disable the GPU idle timer.
 * If SLEEP is racing with the request to disable idle timer
 * MCU FW might not be able to acknowledge the request for disabling idle timer
 * since the doorbell interrupt in MCU has been disabled by FW.
 * In this case host doesn't wait for the acknowledgment.
 * Wake up MCU if it's in SLEEP.
 *
 * This function is useful to cancel the sleep-on-idle for events such as
 * SUSPEND/YIELD/Unplug to avoid a racing with IDLE_EVENT.
 * Caller must hold scheduler lock.
 *
 * Return: 0 on success, error code otherwise
 */
static int panthor_am_fw_cancel_soi(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	int error = 0;

	lockdep_assert_held(&sched->lock);

	if (!panthor_gpu_db_disabled(ptdev)) {
		u32 acked;

		panthor_fw_disable_idle_timer(ptdev);
		error = panthor_fw_glb_wait_acks_with_condition(ptdev, GLB_IDLE_ENABLE,
								&acked, FW_REQ_TIMEOUT_MS,
								panthor_gpu_db_disabled);
		if (error) {
			drm_err(&ptdev->base, "failed to disable GPU idle timer for suspend");
			return error;
		}
	}

	if (panthor_gpu_db_disabled(ptdev)) {
		/* DB notification is disabled by SLEEP.
		 * Wait for MCU to be in HALT state to assure the completion of SLEEP.
		 */
		error = panthor_fw_wait_mcu_status_halted(ptdev);
		if (error) {
			drm_err(&ptdev->base, "timed out for MCU_STATUS to HALT");
			return error;
		}

		if (!panthor_has_gpu_access(ptdev))
			return 0;

		if (drm_WARN_ON_ONCE(&ptdev->base, !panthor_fw_gpu_is_in_sleep(ptdev)))
			return -EINVAL;

		panthor_fw_wakeup_mcu_from_sleep(ptdev);
	}

	return error;
}

/**
 * panthor_am_fw_gpu_suspend() - Suspend GPU with sleep-on-idle disabled
 * @ptdev: Device.
 *
 * This function suspends GPU and waits for the request to complete.
 * Idle timer must be disabled after this function returns.
 *
 * Return: 0 on success, error code otherwise.
 */
static int panthor_am_fw_gpu_suspend(struct panthor_device *ptdev)
{
	KUNIT_STATIC_STUB_REDIRECT(panthor_fw_gpu_suspend, ptdev);
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	int ret;

	if (!panthor_has_gpu_access(ptdev)) {
		panthor_fw_disable_idle_timer(ptdev);
		return 0;
	}

	/* Wake up MCU if already in SLEEP or disable idle timer to prevent SoI
	 * before sending SUSPEND request.
	 * Otherwise doorbell interrupt in MCU might be disabled, as a result
	 * MCU won't respond to SUSPEND request.
	 */
	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_SOI)) {
		ret = panthor_am_fw_cancel_soi(ptdev);
		if (ret)
			goto cancel_soi_fail_exit;
	} else
		panthor_fw_disable_idle_timer(ptdev);

	trace_panthor_device_fw_gpu_suspend_begin(ptdev);
	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface,
			req, GLB_STATE(GLB_STATE_SUSPEND), GLB_STATE_MASK);
	if (panthor_has_gpu_access(ptdev))
		gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	ret = panthor_am_fw_wait_mcu_halted(ptdev);
	if (ret)
		drm_err(&ptdev->base, "Wait for MCU halt failed after sending GPU suspend req");
	else
		trace_panthor_device_fw_gpu_suspend_end(ptdev);

cancel_soi_fail_exit:
	return ret;
}

bool panthor_am_fw_gpu_suspended(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	return GLB_STATE_GET(glb_iface->output->ack) == GLB_STATE_SUSPEND;
}

static void panthor_am_fw_free_csg_ifaces(struct panthor_device *ptdev)
{
	panthor_am_fw_free_csg_set_priv(ptdev);
	panthor_am_fw_free_csg_set_iface(ptdev);
	panthor_free_va_space_for_csg_arrays(ptdev);
}

int panthor_am_fw_toggle_ping_req(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u32 acked;
	int ret;

	/* Return early if DB notification is disabled because of sleep-on-idle */
	if (panthor_gpu_db_disabled(ptdev))
		return 0;

	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack, GLB_PING);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	ret = panthor_am_fw_glb_wait_acks(ptdev, GLB_PING, &acked, PING_TIMEOUT_MS);
	return (ret && panthor_has_gpu_access(ptdev));
}

/**
 * panthor_csf_fw_toggle_fwcfg_update() - Send a FIRMWARE_CONFIG_UPDATE to the firmware.
 * @ptdev: Device.
 *
 * Return:
 *  0 on success,
 *  -ETIMEDOUT if the request fails to trigger or is not acknowledged.
 */
static int panthor_am_fw_toggle_fwcfg_update(struct panthor_device *ptdev)
{
	int ret;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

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
		ret = panthor_am_fw_glb_wait_acks(ptdev, GLB_FWCFG_UPDATE, &acked,
						  FW_REQ_TIMEOUT_MS);

		pm_runtime_put_autosuspend(ptdev->base.dev);
	}

	return ret;
}

static u32 panthor_am_fw_get_max_csgs(struct panthor_device *ptdev)
{
	return MAX_CSGS;
}

/**
 * panthor_am_fw_get_hdr_size() - Get FW header size
 *
 * Return: FW header size.
 */
static u32 panthor_am_fw_get_hdr_size(void)
{
	return sizeof(struct panthor_am_fw_binary_hdr);
}

/**
 * panthor_am_fw_validate_header() - Validate FW binary header
 * @ptdev: Device.
 * @header: FW binary header.
 * @req_size: Requested FW size.
 * @fw_size: Pointer to store actual FW size.
 *
 * Return: 0 on success or error code on failure.
 */
static int panthor_am_fw_validate_header(struct panthor_device *ptdev,
		void *header, u32 req_size, u32 *fw_size)
{
	struct panthor_am_fw_binary_hdr *hdr = (struct panthor_am_fw_binary_hdr *)header;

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

struct panthor_am_fw_global_user_output_iface *
panthor_am_fw_get_global_user_output_iface(struct panthor_device *ptdev)
{
	return ptdev->fw->glb_user_output_block_addr;
}

static const struct panthor_fw_iface_ops panthor_am_fw_iface_ops = {
	.get_hdr_size		= panthor_am_fw_get_hdr_size,
	.validate_header	= panthor_am_fw_validate_header,
	.init_global_iface	= panthor_am_fw_init_global_iface,
	.free_ifaces		= panthor_am_fw_free_csg_ifaces,
	.init_ifaces		= panthor_am_fw_init_ifaces,
	.mcu_set_active		= panthor_am_fw_mcu_set_active,
	.halt_mcu		= panthor_am_fw_halt_mcu,
	.wait_mcu_active	= panthor_am_fw_wait_mcu_active,
	.wait_mcu_halted	= panthor_am_fw_wait_mcu_halted,
	.glb_event_is_fatal	= panthor_am_fw_glb_event_is_fatal,
	.toggle_ping_req	= panthor_am_fw_toggle_ping_req,
	.toggle_fwcfg_update	= panthor_am_fw_toggle_fwcfg_update,
	.set_idle_timer_ns	= panthor_am_fw_glb_iface_input_idle_timer_set_ns,
	.get_csf_version	= panthor_am_fw_get_csf_version,
	.get_max_csgs		= panthor_am_fw_get_max_csgs,
	.gpu_suspend		= panthor_am_fw_gpu_suspend,
	.pre_reset		= panthor_am_fw_pre_reset,
	.post_reset		= panthor_am_fw_post_reset,
	.get_csg_user_input_alloc_size	= panthor_am_fw_get_csg_user_input_alloc_size,
	.alloc_ctx_priv_mem	= panthor_am_fw_alloc_ctx_priv_mem,
	.alloc_ctx_input_mem	= panthor_am_fw_alloc_ctx_input_mem,
	.update_sync_buf_entry_in_ctx_input_iface =
			panthor_am_fw_update_sync_buf_entry_in_ctx_input_iface,
	.update_sync_pages_cnt_in_ctx_input_iface =
			panthor_am_fw_update_sync_pages_cnt_in_ctx_input_iface,
};

void panthor_am_fw_init_iface_ops(struct panthor_device *ptdev)
{
	ptdev->fw->iface_ops = &panthor_am_fw_iface_ops;
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/mocks/am/panthor_mock_fw_am.c"
#include "tests/panthor_fw_am.c"
#endif
