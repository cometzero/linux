// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifdef CONFIG_ARM_ARCH_TIMER
#include <asm/arch_timer.h>
#endif

#include <linux/bitfield.h>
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

#include "panthor_device.h"
#include "panthor_devcoredump.h"
#include "panthor_fw.h"
#include "panthor_fw_common.h"
#include "csf/panthor_fw.h"
#include "am/panthor_fw.h"
#include "panthor_gem.h"
#include "panthor_gpu.h"
#include "panthor_gpu_metrics.h"
#include "panthor_hw.h"
#include "panthor_mmu.h"
#include "panthor_perf.h"
#include "panthor_props.h"
#include "panthor_regs.h"
#include "panthor_sched.h"
#include "panthor_trace.h"

static bool panthor_fw_log_enable;
module_param(panthor_fw_log_enable, bool, 0444);
MODULE_PARM_DESC(panthor_fw_log_enable, "Enable firmware logging");

#define FWLOG_MIN_PAGES 4
#define FWLOG_MAX_PAGES 64

static int panthor_set_fw_log_pages(const char *val, const struct kernel_param *kp)
{
	return param_set_uint_minmax(val, kp, FWLOG_MIN_PAGES, FWLOG_MAX_PAGES);
}

static const struct kernel_param_ops fwlog_pages_ops = {
	.set = panthor_set_fw_log_pages,
	.get = param_get_uint,
};

static unsigned int panthor_fw_log_pages = 4;
module_param_cb(panthor_fw_log_pages, &fwlog_pages_ops, &panthor_fw_log_pages, 0444);
MODULE_PARM_DESC(panthor_fw_log_pages, "Size of fwlog buffer in system page granule.");

/* Default value of 1 */
static bool yield_now_enabled = true;
module_param(yield_now_enabled, bool, 0444);
MODULE_PARM_DESC(yield_now_enabled, "Enable YIELD_NOW/YIELD_IDLE support");

#define CSF_FW_NAME "mali_csffw.bin"

#define PING_INTERVAL_MS			12000
#ifdef CONFIG_DRM_PANTHOR_FW_BOOT_TIMEOUT_MS
#define FW_BOOT_TIMEOUT_MS			CONFIG_DRM_PANTHOR_FW_BOOT_TIMEOUT_MS
#else
#define FW_BOOT_TIMEOUT_MS			2000
#endif
#ifdef CONFIG_DRM_PANTHOR_FW_STOP_TIMEOUT_US
#define FW_STOP_TIMEOUT_US			CONFIG_DRM_PANTHOR_FW_STOP_TIMEOUT_US
#else
#define FW_STOP_TIMEOUT_US			1000000
#endif
#ifdef CONFIG_DRM_PANTHOR_GPU_EXIT_PROTM_TIMEOUT_US
#define GPU_EXIT_PROTM_TIMEOUT_US		CONFIG_DRM_PANTHOR_GPU_EXIT_PROTM_TIMEOUT_US
#else
#define GPU_EXIT_PROTM_TIMEOUT_US		5000
#endif

/*
 * ARMv7 instruction: Branch with Link calls a subroutine at a PC-relative address.
 */
#define ARMV7_T1_BL_IMM_INSTR 0xd800f000

/*
 * ARMv7 instruction: Branch with Link calls a subroutine at a PC-relative address, maximum
 * negative jump offset.
 */
#define ARMV7_T1_BL_IMM_RANGE_MIN -16777216

/*
 * ARMv7 instruction: Branch with Link calls a subroutine at a PC-relative address, maximum
 * positive jump offset.
 */
#define ARMV7_T1_BL_IMM_RANGE_MAX 16777214

/*
 * ARMv7 instruction: Double NOP instructions.
 */
#define ARMV7_DOUBLE_NOP_INSTR 0xbf00bf00

/**
 * panthor_yield_enabled() - Check if firmware-based yield is enabled.
 * @ptdev: Device
 *
 * Returns true if the firmware-based yield feature is enabled for the current GPU.
 *
 * Return: true if enabled, false otherwise.
 */
bool panthor_yield_enabled(struct panthor_device *ptdev)
{
	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_YIELD))
		return false;

	return yield_now_enabled;
}

/**
 * panthor_fw_glb_iface_input_idle_timer_set_ns() - Set idle timer in nanoseconds.
 * @ptdev: Device
 * @value_ns: Timeout value in nanoseconds.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_fw_glb_iface_input_idle_timer_set_ns(struct panthor_device *ptdev,
						 u64 value_ns)
{
	if (!ptdev->fw->iface_ops->set_idle_timer_ns)
		return -EIO;

	return ptdev->fw->iface_ops->set_idle_timer_ns(ptdev, value_ns);
}

/**
 * panthor_fw_csf_version() - Get the CSF firmware version.
 * @ptdev: Device
 *
 * Return: CSF version as a 32-bit value.
 */
u32 panthor_fw_csf_version(struct panthor_device *ptdev)
{
	if (!ptdev->fw->iface_ops->get_csf_version)
		return -EIO;

	return ptdev->fw->iface_ops->get_csf_version(ptdev);
}

struct panthor_kernel_bo *
panthor_fw_alloc_ctx_priv_mem(struct panthor_device *ptdev)
{
	if (ptdev->fw->iface_ops->alloc_ctx_priv_mem)
		return ptdev->fw->iface_ops->alloc_ctx_priv_mem(ptdev);

	return NULL;
}

struct panthor_kernel_bo *
panthor_fw_alloc_ctx_input_mem(struct panthor_device *ptdev)
{
	if (ptdev->fw->iface_ops->alloc_ctx_input_mem)
		return ptdev->fw->iface_ops->alloc_ctx_input_mem(ptdev);

	return NULL;
}

void panthor_fw_update_sync_buf_entry_in_ctx_input_iface(struct panthor_device *ptdev,
			struct panthor_kernel_bo *ctx_input_kbo, u32 index, u64 val)
{
	if (ptdev->fw->iface_ops->update_sync_buf_entry_in_ctx_input_iface)
		return ptdev->fw->iface_ops->update_sync_buf_entry_in_ctx_input_iface(
							ctx_input_kbo, index, val);
}

void panthor_fw_update_sync_pages_cnt_in_ctx_input_iface(struct panthor_device *ptdev,
			struct panthor_kernel_bo *ctx_input_kbo, u32 count)
{
	if (ptdev->fw->iface_ops->update_sync_pages_cnt_in_ctx_input_iface)
		return ptdev->fw->iface_ops->update_sync_pages_cnt_in_ctx_input_iface(
							ctx_input_kbo, count);
}


static int panthor_fw_active_mcu_vm(struct panthor_device *ptdev, struct panthor_vm *vm)
{
	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED))
		return panthor_vm_active_with_jasid(vm, 0, false);
	else
		return panthor_vm_active(vm);
}

/**
 * panthor_fw_vm() - Get the MCU VM object.
 * @ptdev: Device
 *
 * Return: Pointer to the virtual memory object
 */
struct panthor_vm *panthor_fw_vm(struct panthor_device *ptdev)
{
	return ptdev->fw->vm;
}

static void panthor_fw_free_dummy_csg_priv_page(struct panthor_device *ptdev)
{
	panthor_kernel_bo_destroy(ptdev->fw->dummy_csg_priv_kbo);
	ptdev->fw->dummy_csg_priv_kbo = NULL;
}

static int panthor_fw_alloc_dummy_csg_priv_page(struct panthor_device *ptdev)
{
	if (ptdev->fw->dummy_csg_priv_kbo)
		return 0;

	ptdev->fw->dummy_csg_priv_kbo = panthor_kernel_bo_create(ptdev,
								 panthor_fw_vm(ptdev), PAGE_SIZE,
								 DRM_PANTHOR_BO_NO_MMAP,
								 DRM_PANTHOR_KBO_SKIP_GPU_MAP,
								 0, 0,
								 "csg_private_dummy_page");
	if (IS_ERR(ptdev->fw->dummy_csg_priv_kbo))
		return PTR_ERR(ptdev->fw->dummy_csg_priv_kbo);

	return 0;
}

static int panthor_fw_binary_iter_read(struct panthor_device *ptdev,
				       struct panthor_fw_binary_iter *iter,
				       void *out, size_t size)
{
	size_t new_offset = iter->offset + size;

	if (new_offset > iter->size || new_offset < iter->offset) {
		drm_err(&ptdev->base, "Firmware too small\n");
		return -EINVAL;
	}

	memcpy(out, iter->data + iter->offset, size);
	iter->offset = new_offset;
	return 0;
}

static int panthor_fw_binary_sub_iter_init(struct panthor_device *ptdev,
					   struct panthor_fw_binary_iter *iter,
					   struct panthor_fw_binary_iter *sub_iter,
					   size_t size)
{
	size_t new_offset = iter->offset + size;

	if (new_offset > iter->size || new_offset < iter->offset) {
		drm_err(&ptdev->base, "Firmware entry too long\n");
		return -EINVAL;
	}

	sub_iter->offset = 0;
	sub_iter->data = iter->data + iter->offset;
	sub_iter->size = size;
	iter->offset = new_offset;
	return 0;
}

static void panthor_fw_init_section_mem(struct panthor_device *ptdev,
					struct panthor_fw_section *section)
{
	struct panthor_fw_section_iface *iface;
	bool was_mapped;
	int ret;

	if (!section)
		return;

	if (!section->data)
		return;

	if (section->flags & CSF_FW_BINARY_IFACE_ENTRY_DYNAMIC)
		return;

	iface = (struct panthor_fw_section_iface *)(section->data);
	was_mapped = section->mem->kmap;
	if (!iface->data.size && !(section->flags & CSF_FW_BINARY_IFACE_ENTRY_ZERO))
		return;

	ret = panthor_kernel_bo_vmap(section->mem);
	if (ret) {
		drm_err(&ptdev->base, "panthor_kernel_bo_vmap failed: %d", ret);
		return;
	}

	memcpy(section->mem->kmap, iface->data.buf, iface->data.size);
	if (section->flags & CSF_FW_BINARY_IFACE_ENTRY_ZERO) {
		memset(section->mem->kmap + iface->data.size, 0,
		       panthor_kernel_bo_size(section->mem) - iface->data.size);
	}

	if (!was_mapped)
		panthor_kernel_bo_vunmap(section->mem);
}

static int panthor_fw_load_section_entry(struct panthor_device *ptdev,
					 const struct firmware *fw,
					 struct panthor_fw_binary_iter *iter,
					 u32 ehdr)
{
	ssize_t vm_pgsz = panthor_vm_page_size(ptdev->fw->vm);
	struct panthor_fw_binary_section_entry_hdr hdr;
	struct panthor_fw_section_iface *iface;
	struct panthor_fw_section *section;
	bool is_protm_section = false;
	int ret;

	ret = panthor_fw_binary_iter_read(ptdev, iter, &hdr, sizeof(hdr));
	if (ret)
		return ret;

	if (hdr.va.end == hdr.va.start) {
		drm_info(&ptdev->base, "Firmware contains 0 size section entry\n");
		return 0;
	}

	if (hdr.data.end < hdr.data.start) {
		drm_err(&ptdev->base, "Firmware corrupted, data.end < data.start (0x%x < 0x%x)\n",
			hdr.data.end, hdr.data.start);
		return -EINVAL;
	}

	if (hdr.va.end < hdr.va.start) {
		drm_err(&ptdev->base, "Firmware corrupted, hdr.va.end < hdr.va.start (0x%x < 0x%x)\n",
			hdr.va.end, hdr.va.start);
		return -EINVAL;
	}

	if (hdr.data.end > fw->size) {
		drm_err(&ptdev->base, "Firmware corrupted, file truncated? data_end=0x%x > fw size=0x%zx\n",
			hdr.data.end, fw->size);
		return -EINVAL;
	}

	if ((hdr.data.end - hdr.data.start) > (hdr.va.end - hdr.va.start)) {
		drm_err(&ptdev->base,
			"Firmware corrupted, data section bigger than VA section (0x%x > 0x%x)\n",
			hdr.data.end - hdr.data.start, hdr.va.end - hdr.va.start);
		return -EINVAL;
	}

	if (!IS_ALIGNED(hdr.va.start, vm_pgsz) || !IS_ALIGNED(hdr.va.end, vm_pgsz)) {
		drm_err(&ptdev->base, "Firmware corrupted, virtual addresses not page aligned: 0x%x-0x%x\n",
			hdr.va.start, hdr.va.end);
		return -EINVAL;
	}

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED)) {
		if (hdr.flags & ~CSF_FW_BINARY_IFACE_ENTRY_SUPPORTED_FLAGS_FW_SCHED) {
			drm_err(&ptdev->base,
				"Firmware contains interface with unsupported flags (0x%x)\n",
				hdr.flags);
			return -EINVAL;
		}
	} else {
		if (hdr.flags & ~CSF_FW_BINARY_IFACE_ENTRY_SUPPORTED_FLAGS) {
			drm_err(&ptdev->base,
				"Firmware contains interface with unsupported flags (0x%x)\n",
				hdr.flags);
			return -EINVAL;
		}
	}

	if ((hdr.flags & CSF_FW_BINARY_IFACE_ENTRY_PROT) && !ptdev->protm.heap) {
		drm_warn(&ptdev->base,
			 "Firmware protected mode entry not be supported, ignoring");

		return 0;
	} else if ((hdr.flags & CSF_FW_BINARY_IFACE_ENTRY_PROT) && ptdev->protm.heap) {
		drm_info(&ptdev->base, "Firmware protected mode entry supported");
		is_protm_section = true;
	}

	if (hdr.va.start == CSF_MCU_SHARED_REGION_START &&
	    !(hdr.flags & CSF_FW_BINARY_IFACE_ENTRY_SHARED)) {
		drm_err(&ptdev->base,
			"Interface at 0x%llx must be shared", CSF_MCU_SHARED_REGION_START);
		return -EINVAL;
	}

	section = drmm_kzalloc(&ptdev->base, sizeof(*section), GFP_KERNEL);
	if (!section)
		return -ENOMEM;

	iface = drmm_kzalloc(&ptdev->base, sizeof(*iface), GFP_KERNEL);
	if (!iface)
		return -ENOMEM;

	section->type = CSF_FW_BINARY_ENTRY_TYPE_IFACE;

	section->flags = hdr.flags;
	iface->va.start = hdr.va.start;
	iface->va.end = hdr.va.end;
	iface->data.size = hdr.data.end - hdr.data.start;

	if (iface->data.size > 0) {
		void *data = drmm_kmalloc(&ptdev->base, iface->data.size, GFP_KERNEL);

		if (!data)
			return -ENOMEM;

		memcpy(data, fw->data + hdr.data.start, iface->data.size);
		iface->data.buf = data;
	}

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED)) {
		void *name_entry = (void *)iter->data + iter->offset;
		u32 name_len = strnlen(name_entry, iter->size - iter->offset);
		char *name;

		if (iter->size < (iter->offset + name_len + 1 + sizeof(u32))) {
			drm_err(&ptdev->base, "Memory setup too short to contain virtual exe start");
			return -EINVAL;
		}

		name = drmm_kmalloc(&ptdev->base, name_len + 1, GFP_KERNEL);

		if (!name)
			return -ENOMEM;

		memcpy(name, iter->data + iter->offset, name_len);
		name[name_len] = '\0';
		section->name = name;
		iface->va.exe_start = *((u32 *)(iter->data + iter->offset + name_len + 1));
	} else {
		if (iter->size < iter->offset + sizeof(u32)) {
			drm_err(&ptdev->base, "Memory setup too short to contain virtual exe start");
			return -EINVAL;
		}

		iface->va.exe_start = *((u32 *)(iter->data + iter->offset));
	}

	section->data = iface;

	if (iface->va.start < (CSF_MCU_SHARED_REGION_START + CSF_MCU_SHARED_REGION_SIZE) &&
	    (hdr.flags & CSF_FW_BINARY_IFACE_ENTRY_DYNAMIC))
		return -EINVAL;

	if (hdr.flags & CSF_FW_BINARY_IFACE_ENTRY_FULLY_BACKED &&
		iface->va.start >= (CSF_MCU_SHARED_REGION_START + CSF_MCU_SHARED_REGION_SIZE)) {
		ret = panthor_fw_alloc_dummy_csg_priv_page(ptdev);
		if (ret)
			return ret;

		ret = panthor_vm_map_bo_range(panthor_fw_vm(ptdev),
					      to_panthor_bo(ptdev->fw->dummy_csg_priv_kbo->obj), 0,
					      hdr.va.end - hdr.va.start, hdr.va.start,
					      DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
					      DRM_PANTHOR_VM_BIND_OP_MAP_READONLY |
					      DRM_PANTHOR_VM_BIND_OP_MAP_SINGLE_PAGE);

		if (ret)
			return ret;
	} else if (!(hdr.flags & CSF_FW_BINARY_IFACE_ENTRY_DYNAMIC) &&
		   hdr.va.start < hdr.va.end) {
		u32 cache_mode = section->flags & CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_MASK;
		bool shared = !!(section->flags & CSF_FW_BINARY_IFACE_ENTRY_SHARED);
		u64 vm_map_flags = 0;
		u32 section_size = iface->va.end - iface->va.start;
		u64 va = iface->va.start;
		u32 bo_flags = 0;

		if (!(section->flags & CSF_FW_BINARY_IFACE_ENTRY_WR))
			vm_map_flags |= DRM_PANTHOR_VM_BIND_OP_MAP_READONLY;

		if (!(section->flags & CSF_FW_BINARY_IFACE_ENTRY_EX))
			vm_map_flags |= DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC;

		switch (cache_mode) {
		/* Uncached and non coherent GPU mapping */
		case CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_NONE:
			vm_map_flags |= DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED;
			break;
		/**
		 * Uncached and coherent GPU mapping
		 * The mapping only needs to be coherent if its shared with the host.
		 */
		case CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_UNCACHED_COHERENT:
		/**
		 * CSF GPU's fallback from CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_CACHED_COHERENT
		 * to CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_UNCACHED_COHERENT due to lack of
		 * full ACE support.
		 */
		case CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_CACHED_COHERENT:
			vm_map_flags |= DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED;
			/* Shared means shared with host, requires a persistent CPU mapping */
			if (ptdev->coherent && shared) {
				vm_map_flags |= DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT;
				bo_flags |= DRM_PANTHOR_BO_WB_MMAP;
			}
			break;
		}

		section->mem = panthor_kernel_bo_create(ptdev, panthor_fw_vm(ptdev),
					section_size,
					DRM_PANTHOR_BO_NO_MMAP | bo_flags,
					(is_protm_section ? DRM_PANTHOR_KBO_PROTECTED_HEAP : 0),
					vm_map_flags, va, "fw_section_load");
		if (IS_ERR(section->mem)) {
			ret = PTR_ERR(section->mem);
			drm_err(&ptdev->base, "fw: Failed to allocate section 0x%X - 0x%X: err = %d\n",
					iface->va.start, iface->va.end, ret);
			section->mem = NULL;

			return ret;
		}
	}

	list_add_tail(&section->node, &ptdev->fw->sections);

	if (hdr.va.start == CSF_MCU_SHARED_REGION_START)
		ptdev->fw->shared_section = section;

	return 0;
}

static char *panthor_fw_read_section_name(struct panthor_device *ptdev,
					  struct panthor_fw_binary_iter *iter)
{
	int ret;
	char *name;
	const u32 name_len = iter->size - iter->offset;

	if (!name_len)
		return ERR_PTR(-EINVAL);

	name = drmm_kzalloc(&ptdev->base, name_len + 1, GFP_KERNEL);
	if (!name)
		return ERR_PTR(-ENOMEM);

	ret = panthor_fw_binary_iter_read(ptdev, iter, name, name_len);
	if (ret)
		goto free_name;

	name[name_len] = '\0';

	return name;

free_name:
	drmm_kfree(&ptdev->base, name);

	return ERR_PTR(ret);
}

static struct panthor_fw_section *
panthor_fw_init_section(struct panthor_device *ptdev, char *name, u32 type, void *data)
{
	struct panthor_fw_section *section;

	section = drmm_kzalloc(&ptdev->base, sizeof(*section), GFP_KERNEL);
	if (!section)
		return ERR_PTR(-ENOMEM);

	section->name = name;
	section->type = type;
	section->data = data;
	list_add_tail(&section->node, &ptdev->fw->sections);

	return section;
}

static int panthor_fw_read_cfg(struct panthor_device *ptdev,
			       const struct firmware *fw,
			       struct panthor_fw_binary_iter *iter,
			       u32 ehdr)
{
	struct panthor_fw_section *section;
	struct panthor_fw_cfg_info_hdr hdr;
	struct panthor_fw_section_cfg *cfg_data;
	char *name;
	int ret;

	ret = panthor_fw_binary_iter_read(ptdev, iter, &hdr, sizeof(hdr));
	if (ret)
		return ret;

	cfg_data = drmm_kzalloc(&ptdev->base, sizeof(*cfg_data), GFP_KERNEL);
	if (!cfg_data)
		return -ENOMEM;

	name = panthor_fw_read_section_name(ptdev, iter);
	if (IS_ERR(name)) {
		drm_err(&ptdev->base, "Could not read fw data buffer name, err = %pe",
			name);
		goto free_cfg_data;
	}

	cfg_data->hdr = hdr;

	section = panthor_fw_init_section(ptdev, name, CSF_FW_BINARY_ENTRY_TYPE_CONFIG,
					  (void *)cfg_data);
	if (IS_ERR(section)) {
		ret = PTR_ERR(section);
		goto free_cfg_data;
	}

	if (!strcmp(section->name, "Log verbosity"))
		ptdev->fw->fwlog.verbosity = section;

	return 0;

free_cfg_data:
	drmm_kfree(&ptdev->base, cfg_data);

	return ret;
}

static int panthor_fw_load_data_buffer_entry(struct panthor_device *ptdev,
					     const struct firmware *fw,
					     struct panthor_fw_binary_iter *iter,
					     u32 ehdr)
{
	struct panthor_fw_data_buffer_entry_hdr hdr;
	struct panthor_fw_section_data_buffer *tbuf;
	struct panthor_fw_section *section;
	char *name;
	int ret;

	ret = panthor_fw_binary_iter_read(ptdev, iter, &hdr, sizeof(hdr));
	if (ret)
		return ret;

	tbuf = drmm_kzalloc(&ptdev->base, sizeof(*tbuf), GFP_KERNEL);
	if (!tbuf)
		return -ENOMEM;

	name = panthor_fw_read_section_name(ptdev, iter);
	if (IS_ERR(name)) {
		drm_err(&ptdev->base, "Could not read fw data buffer name, err = %pe",
			name);
		goto free_tbuf;
	}

	tbuf->hdr = hdr;

	section = panthor_fw_init_section(ptdev, name, CSF_FW_BINARY_ENTRY_TYPE_DATA_BUFFER,
					  (void *)tbuf);
	if (IS_ERR(section)) {
		ret = PTR_ERR(section);
		goto free_tbuf;
	}

	if (!strcmp(name, "fwlog"))
		ptdev->fw->fwlog.data = section;
	if (!strcmp(name, "timeline"))
		ptdev->fw->timeline_section = section;
	if (!strcmp(name, "gpu_metrics"))
		ptdev->fw->gpu_metrics_section = section;

	return 0;

free_tbuf:
	drmm_kfree(&ptdev->base, tbuf);

	return ret;
}

static int panthor_fw_load_timeline_metadata_entry(struct panthor_device *ptdev,
						   const struct firmware *fw,
						   struct panthor_fw_binary_iter *iter,
						   u32 ehdr)
{
	struct panthor_fw_timeline_metadata_entry_hdr hdr;
	struct panthor_fw_section_timeline_metadata *tbuf;
	struct panthor_fw_section *section;
	char *name;
	int ret;

	ret = panthor_fw_binary_iter_read(ptdev, iter, &hdr, sizeof(hdr));
	if (ret)
		return ret;

	tbuf = drmm_kzalloc(&ptdev->base, sizeof(*tbuf), GFP_KERNEL);
	if (!tbuf)
		return -ENOMEM;

	name = panthor_fw_read_section_name(ptdev, iter);
	if (IS_ERR(name))
		goto free_tbuf;

	tbuf->hdr = hdr;
	tbuf->data = fw->data + hdr.start_offset;

	section = panthor_fw_init_section(ptdev, name, CSF_FW_BINARY_ENTRY_TYPE_TIMELINE_METADATA,
					  (void *)tbuf);
	if (IS_ERR(section)) {
		ret = PTR_ERR(section);
		goto free_tbuf;
	}

	if (!strcmp(name, "timeline_header"))
		ptdev->fw->timeline_metadata_section = section;

	return 0;

free_tbuf:
	drmm_kfree(&ptdev->base, tbuf);

	return ret;
}

static int panthor_fw_load_func_call_list_entry(struct panthor_device *ptdev,
						const struct firmware *fw,
						struct panthor_fw_binary_iter *iter,
						u32 ehdr)
{
	u32 section_size = CSF_FW_BINARY_ENTRY_SIZE(ehdr);
	struct panthor_fw_func_call_list_entry_hdr hdr;
	int ret;

	if (section_size < sizeof(hdr)) {
		drm_err(&ptdev->base,
			"Function call list section size too small (0x%X < 0x%zX)",
			section_size, sizeof(hdr));
		return -EINVAL;
	}

	ret = panthor_fw_binary_iter_read(ptdev, iter, &hdr, sizeof(hdr));
	if (ret)
		return ret;

	ptdev->fw->func_call_list = hdr;

	return 0;
}

static int panthor_fw_load_page_fault_count_entry(struct panthor_device *ptdev,
						const struct firmware *fw,
						struct panthor_fw_binary_iter *iter,
						u32 ehdr)
{
	int ret = panthor_fw_binary_iter_read(ptdev, iter, &ehdr, sizeof(ehdr));

	if (ret)
		return ret;

	ptdev->page_fault_count.ptr_addr = ehdr;
	if (!ehdr)
		drm_warn(&ptdev->base, "Page fault count FW present but no address specified\n");

	return 0;
}

static int panthor_fw_read_build_info(struct panthor_device *ptdev,
				      const struct firmware *fw,
				      struct panthor_fw_binary_iter *iter,
				      u32 ehdr)
{
	struct panthor_fw_build_info_hdr hdr;
	static const char git_sha_header[] = "git_sha: ";
	const int header_len = sizeof(git_sha_header) - 1;
	int ret;

	ret = panthor_fw_binary_iter_read(ptdev, iter, &hdr, sizeof(hdr));
	if (ret)
		return ret;

	if (hdr.meta_start > fw->size ||
	    hdr.meta_size > fw->size - hdr.meta_start ||
	    hdr.meta_size < header_len) {
		drm_err(&ptdev->base, "Firmware build info corrupt\n");
		/* We don't need the build info, so continue */
		return 0;
	}

	if (memcmp(git_sha_header, fw->data + hdr.meta_start, header_len)) {
		/* Not the expected header, this isn't metadata we understand */
		return 0;
	}

	/* Check that the git SHA is NULL terminated as expected */
	if (fw->data[hdr.meta_start + hdr.meta_size - 1] != '\0') {
		drm_warn(&ptdev->base, "Firmware's git sha is not NULL terminated\n");
		/* Don't treat as fatal */
		return 0;
	}

	drm_info(&ptdev->base, "Firmware git sha: %s\n",
		 fw->data + hdr.meta_start + header_len);

	return 0;
}

static void
panthor_reload_fw_sections(struct panthor_device *ptdev, bool full_reload)
{
	struct panthor_fw_section *section;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "reload_fw_sections");

	list_for_each_entry(section, &ptdev->fw->sections, node) {
		struct panthor_fw_section_iface *iface = section->data;
		struct sg_table *sgt;

		if (section->type != CSF_FW_BINARY_ENTRY_TYPE_IFACE)
			continue;

		if (!full_reload && !(section->flags & CSF_FW_BINARY_IFACE_ENTRY_WR))
			continue;

		if (section->flags & CSF_FW_BINARY_IFACE_ENTRY_DYNAMIC)
			continue;

		panthor_fw_init_section_mem(ptdev, section);

		/* Skip cache flush if there was no access made to the section
		 * to either zero it or to copy the data to it from the FW image.
		 */
		if (!iface->data.size && !(section->flags & CSF_FW_BINARY_IFACE_ENTRY_ZERO))
			continue;

		sgt = to_panthor_bo(section->mem->obj)->dmap.sgt;
		/* An sgt should have been requested when the kernel BO was GPU-mapped. */
		if (!drm_WARN_ON_ONCE(&ptdev->base, !sgt))
			dma_sync_sgtable_for_device(ptdev->base.dev, sgt, DMA_TO_DEVICE);
	}
}

static int panthor_fw_load_entry(struct panthor_device *ptdev,
				 const struct firmware *fw,
				 struct panthor_fw_binary_iter *iter)
{
	struct panthor_fw_binary_iter eiter;
	u32 ehdr;
	int ret;

	ret = panthor_fw_binary_iter_read(ptdev, iter, &ehdr, sizeof(ehdr));
	if (ret)
		return ret;

	if ((iter->offset % sizeof(u32)) ||
	    (CSF_FW_BINARY_ENTRY_SIZE(ehdr) % sizeof(u32))) {
		drm_err(&ptdev->base, "Firmware entry isn't 32 bit aligned, offset=0x%x size=0x%x\n",
			(u32)(iter->offset - sizeof(u32)), CSF_FW_BINARY_ENTRY_SIZE(ehdr));
		return -EINVAL;
	}

	if (panthor_fw_binary_sub_iter_init(ptdev, iter, &eiter,
					    CSF_FW_BINARY_ENTRY_SIZE(ehdr) - sizeof(ehdr)))
		return -EINVAL;

	switch (CSF_FW_BINARY_ENTRY_TYPE(ehdr)) {
	case CSF_FW_BINARY_ENTRY_TYPE_IFACE:
		return panthor_fw_load_section_entry(ptdev, fw, &eiter, ehdr);
	case CSF_FW_BINARY_ENTRY_TYPE_BUILD_INFO_METADATA:
		return panthor_fw_read_build_info(ptdev, fw, &eiter, ehdr);
	case CSF_FW_BINARY_ENTRY_TYPE_DATA_BUFFER:
		return panthor_fw_load_data_buffer_entry(ptdev, fw, &eiter, ehdr);
	case CSF_FW_BINARY_ENTRY_TYPE_TIMELINE_METADATA:
		return panthor_fw_load_timeline_metadata_entry(ptdev, fw, &eiter, ehdr);
	case CSF_FW_BINARY_ENTRY_TYPE_CONFIG:
		return panthor_fw_read_cfg(ptdev, fw, &eiter, ehdr);
	case CSF_FW_BINARY_ENTRY_TYPE_FUNC_CALL_LIST:
		return panthor_fw_load_func_call_list_entry(ptdev, fw, &eiter, ehdr);
	case CSF_FW_BINARY_ENTRY_TYPE_PAGE_FAULT_COUNT:
		return panthor_fw_load_page_fault_count_entry(ptdev, fw, &eiter, ehdr);

	/* FIXME: handle those entry types? */
	case CSF_FW_BINARY_ENTRY_TYPE_FUTF_TEST:
		return 0;
	default:
		break;
	}

	if (ehdr & CSF_FW_BINARY_ENTRY_OPTIONAL)
		return 0;

	drm_err(&ptdev->base,
		"Unsupported non-optional entry type %u in firmware\n",
		CSF_FW_BINARY_ENTRY_TYPE(ehdr));
	return -EINVAL;
}

static int panthor_fw_load(struct panthor_device *ptdev)
{
	const struct firmware *fw = NULL;
	struct panthor_fw_binary_iter iter = {};
	u32 hdr_size = ptdev->fw->iface_ops->get_hdr_size();
	void *hdr;
	char fw_path[128];
	u32 size;
	int ret;

	hdr = drmm_kzalloc(&ptdev->base, hdr_size, GFP_KERNEL);
	if (!hdr)
		return -ENOMEM;

	snprintf(fw_path, sizeof(fw_path), "arm/mali/arch%d.%d/%s",
			ptdev->gpu_id.arch_major,
			ptdev->gpu_id.arch_minor,
			CSF_FW_NAME);

	ret = request_firmware(&fw, fw_path, ptdev->base.dev);
	if (ret) {
		drm_err(&ptdev->base, "Failed to load firmware image '%s'\n",
			CSF_FW_NAME);
		drmm_kfree(&ptdev->base, hdr);
		return ret;
	}

	iter.data = fw->data;
	iter.size = fw->size;
	ret = panthor_fw_binary_iter_read(ptdev, &iter, hdr, hdr_size);
	if (ret)
		goto out;

	ret = ptdev->fw->iface_ops->validate_header(ptdev, hdr, fw->size, &size);
	if (ret)
		goto out;

	iter.size = size;

	while (iter.offset < size) {
		ret = panthor_fw_load_entry(ptdev, fw, &iter);
		if (ret)
			goto out;
	}

	if (!ptdev->fw->shared_section) {
		drm_err(&ptdev->base, "Shared interface region not found\n");
		ret = -EINVAL;
		goto out;
	}

out:
	release_firmware(fw);
	drmm_kfree(&ptdev->base, hdr);
	return ret;
}

struct panthor_fw_section *panthor_get_fw_image_section(
			struct panthor_device *ptdev,
			u64 gpu_va, u64 size, bool is_protected)
{
	struct panthor_fw_section *section;
	struct panthor_fw_section_iface *iface;

	list_for_each_entry(section, &ptdev->fw->sections, node) {
		if (section->type != CSF_FW_BINARY_ENTRY_TYPE_IFACE)
			continue;

		iface = (struct panthor_fw_section_iface *)(section->data);
		if ((gpu_va >= iface->va.start) && ((gpu_va + size) <= iface->va.end) &&
		   !(is_protected ^ ((section->flags & CSF_FW_BINARY_IFACE_ENTRY_PROT) ? 1 : 0)))
			return section;
	}

	return NULL;
}

struct page *panthor_fw_get_glb_user_output_block_page(struct panthor_device *ptdev)
{
	return ptdev->fw->glb_user_output_block_page;
}

struct page *panthor_fw_get_dummy_glb_user_output_block_page(struct panthor_device *ptdev)
{
	return to_panthor_bo(ptdev->fw->dummy_csg_priv_kbo->obj)->backing.pages[0];
}

static int panthor_fw_allocate_section(struct panthor_device *ptdev,
				       struct panthor_fw_section *section)
{
	struct panthor_fw_section_iface *iface;
	struct panthor_gem_object *bo;
	int ret = 0;

	if (!section->mem)
		return 0;

	iface = (struct panthor_fw_section_iface *)(section->data);
	if (drm_WARN_ON(&ptdev->base, section->mem->va_node->start != iface->va.start))
		return -EINVAL;

	if (section->flags & CSF_FW_BINARY_IFACE_ENTRY_SHARED) {
		ret = panthor_kernel_bo_vmap(section->mem);
		if (ret)
			return ret;
	}

	panthor_fw_init_section_mem(ptdev, section);
	bo = to_panthor_bo(section->mem->obj);
	/* An sgt should have been requested when the kernel BO was GPU-mapped. */
	if (drm_WARN_ON_ONCE(&ptdev->base, !bo->dmap.sgt))
		return -EINVAL;

	/* Skip cache flush if there was no access made to the section
	 * to either zero it or to copy the data to it from the FW image.
	 */
	if (!iface->data.size && !(section->flags & CSF_FW_BINARY_IFACE_ENTRY_ZERO))
		return 0;

	dma_sync_sgtable_for_device(ptdev->base.dev, bo->dmap.sgt, DMA_TO_DEVICE);

	return 0;
}

static int panthor_fw_allocate_sections(struct panthor_device *ptdev)
{
	int ret = 0;
	struct panthor_fw_section *section;

	list_for_each_entry(section, &ptdev->fw->sections, node) {

		if (section->type != CSF_FW_BINARY_ENTRY_TYPE_IFACE)
			continue;

		ret = panthor_fw_allocate_section(ptdev, section);
		if (ret != 0)
			break;
	}

	return ret;
}

/**
 * iface_fw_to_section_cpu_addr() - Gets the BO-backed CPU address of an MCU
 *                                  address, along with the FW section that
 *                                  contains it. If the BO was not already
 *                                  mapped into the kernel then the mapping
 *                                  will be created.
 * @ptdev: Device.
 * @mcu_va: MCU address.
 * @bo: Pointer to output the backing BO
 * @needs_unmap: Indicates whether the CPU address needs unmaping
 *
 * To unmap the CPU address, call panthor_kernel_bo_vunmap(bo)
 *
 * Return: The CPU address associated with the BO backing the MCU VA
 */
static void *iface_fw_to_section_cpu_addr(struct panthor_device *ptdev,
					  u32 mcu_va,
					  struct panthor_kernel_bo **bo,
					  bool *needs_unmap)
{
	struct panthor_fw_section *iter_section;

	if (!ptdev || !bo || !needs_unmap)
		return NULL;

	list_for_each_entry(iter_section, &ptdev->fw->sections, node) {
		struct panthor_fw_section_iface *iface;

		if (iter_section->type != CSF_FW_BINARY_ENTRY_TYPE_IFACE)
			continue;

		iface = (struct panthor_fw_section_iface *)(iter_section->data);

		if (iface->va.start <= mcu_va && mcu_va < iface->va.end) {
			u32 offset = mcu_va - iface->va.start;

			if (!iter_section->mem || !iter_section->mem->obj)
				continue;

			if (offset + sizeof(u32) > iter_section->mem->obj->size)
				continue;

			*needs_unmap = false;
			if (!iter_section->mem->kmap) {
				if (panthor_kernel_bo_vmap(iter_section->mem))
					return NULL;
				*needs_unmap = true;
			}

			*bo = iter_section->mem;

			return (void *)(iter_section->mem->kmap + offset);
		}
	}

	return NULL;
}

/**
 * iface_fw_to_section_data_addr() - Find the FW section data address of an MCU
 *                                   address
 * @ptdev: Device.
 * @mcu_va: MCU address.
 * Return: The address within a panthor_fw_section_iface->data.buf
 */
static void *iface_fw_to_section_data_addr(struct panthor_device *ptdev, u32 mcu_va)
{
	struct panthor_fw_section *section;

	if (!ptdev)
		return NULL;

	list_for_each_entry(section, &ptdev->fw->sections, node) {
		struct panthor_fw_section_iface *iface;

		if (section->type != CSF_FW_BINARY_ENTRY_TYPE_IFACE)
			continue;

		iface = (struct panthor_fw_section_iface *)(section->data);
		if (!iface->data.buf)
			continue;

		if (iface->va.start <= mcu_va && mcu_va <= iface->va.end) {
			u32 offset = mcu_va - iface->va.start;

			if (offset + sizeof(u32) >= iface->data.size)
				continue;

			return (void *)(iface->data.buf + offset);
		}
	}

	return NULL;
}

static void *iface_fw_to_exe_section_data_addr(struct panthor_device *ptdev, u32 mcu_va)
{
	struct panthor_fw_section *section;
	void *match_addr = NULL;

	if (!ptdev)
		return NULL;

	list_for_each_entry(section, &ptdev->fw->sections, node) {
		struct panthor_fw_section_iface *iface;

		if (section->type != CSF_FW_BINARY_ENTRY_TYPE_IFACE)
			continue;

		iface = (struct panthor_fw_section_iface *)(section->data);

		if (!iface->data.buf)
			continue;

		if (iface->va.exe_start <= mcu_va &&
			mcu_va <= (iface->va.exe_start + iface->data.size)) {
			u32 offset = mcu_va - iface->va.exe_start;

			match_addr = (void *)(iface->data.buf + offset);
			if (iface->va.start == iface->va.exe_start)
				continue;
		}
	}

	return match_addr;
}

static u32 panthor_get_cache_line_alignment(struct panthor_device *ptdev)
{
	u32 cpu_cache_line_size = cache_line_size();
	u32 l2_features = ptdev->gpu_info.l2_features;
	u32 gpu_cache_line_size = GPU_L2_FEATURES_LINE_SIZE(l2_features);

	return max_t(u32, cpu_cache_line_size, gpu_cache_line_size);
}

/**
 * The architectural layout for imm32 is described as
 * SignExtend(S:I1:I2:imm10:imm11:'0', 32); in the
 * ARM v7-M Architecture Reference Manual.
 *
 */
#define ARMV7_BL_IMM32_S     BIT(24)
#define ARMV7_BL_IMM32_I1    BIT(23)
#define ARMV7_BL_IMM32_I2    BIT(22)
#define ARMV7_BL_IMM32_IMM10 GENMASK(21, 12)
#define ARMV7_BL_IMM32_IMM11 GENMASK(11, 1)

/*
 * The patched instruction is written back as a raw little-endian u32, so the
 * BL halfwords appear swapped relative to the architecture manual diagrams.
 */
#define ARMV7_BL_S     BIT(10)
#define ARMV7_BL_IMM10 GENMASK(9, 0)
#define ARMV7_BL_J1    BIT(29)
#define ARMV7_BL_J2    BIT(27)
#define ARMV7_BL_IMM11 GENMASK(26, 16)

static int panthor_fw_patch_bl_instr(struct panthor_device *ptdev, u32 calling_address,
				     u32 callee_address, u32 *bl_instr)
{
	const u32 imm32 = callee_address - calling_address - 4;
	u32 instr = ARMV7_T1_BL_IMM_INSTR;

	if (ARMV7_T1_BL_IMM_RANGE_MIN > (s32)imm32 ||
		ARMV7_T1_BL_IMM_RANGE_MAX < (s32)imm32) {
		drm_warn(&ptdev->base, "FW log patch 0x%x out of range, skipping",
			 calling_address);
		return -EINVAL;
	}

	const u32 sign = FIELD_GET(ARMV7_BL_IMM32_S, imm32);
	const u32 i1 = FIELD_GET(ARMV7_BL_IMM32_I1, imm32);
	const u32 i2 = FIELD_GET(ARMV7_BL_IMM32_I2, imm32);
	const u32 imm10 = FIELD_GET(ARMV7_BL_IMM32_IMM10, imm32);
	const u32 imm11 = FIELD_GET(ARMV7_BL_IMM32_IMM11, imm32);

	const u32 j1 = !(i1 ^ sign);
	const u32 j2 = !(i2 ^ sign);

	instr |= FIELD_PREP(ARMV7_BL_S, sign);
	instr |= FIELD_PREP(ARMV7_BL_IMM10, imm10);
	instr |= FIELD_PREP(ARMV7_BL_J1, j1);
	instr |= FIELD_PREP(ARMV7_BL_J2, j2);
	instr |= FIELD_PREP(ARMV7_BL_IMM11, imm11);

	*bl_instr = instr;

	return 0;
}

static int panthor_fw_patch_logging_calls(struct panthor_device *ptdev)
{
	u32 start_va = ptdev->fw->func_call_list.start_address;
	u32 end_va = ptdev->fw->func_call_list.end_address;
	u32 entry_va;

	for (entry_va = start_va; entry_va + sizeof(u32) < end_va; entry_va += 2 * sizeof(u32)) {

		u32 *calling_address_p = iface_fw_to_section_data_addr(ptdev, entry_va);
		u32 *callee_address_p =
				iface_fw_to_section_data_addr(ptdev, entry_va + sizeof(u32));
		u32 bl_instr;

		if (!calling_address_p || !callee_address_p) {
			drm_err(&ptdev->base, "Failed to get FW addresses for 0x%X-0x%zX\n",
							entry_va, entry_va + sizeof(u32));
			return -EINVAL;
		}

		if (panthor_fw_patch_bl_instr(ptdev, *calling_address_p, *callee_address_p,
						 &bl_instr))
			continue;

		u32 *calling_address_fw = iface_fw_to_exe_section_data_addr(ptdev,
									    *calling_address_p);

		if (!calling_address_fw) {
			drm_err(&ptdev->base,
				"Failed to get FW address for call site 0x%X\n",
				*calling_address_p);

			return -EINVAL;
		}

		*calling_address_fw = bl_instr;
	}

	return 0;
}

static int reserve_fw_header_ptrs(struct panthor_device *ptdev, struct panthor_kernel_bo *kbo,
				  u64 *offset, u32 **cpu_addr, u32 *mcu_va, u32 init)
{
	const u32 cache_line = panthor_get_cache_line_alignment(ptdev);

	if (*offset > panthor_kernel_bo_size(kbo) - cache_line) {
		drm_err(&ptdev->base, "No space in ptr_kbo for patching!");
		return -ENOMEM;
	}

	*cpu_addr = (u32 *)(((u8 *)kbo->kmap) + *offset);
	*mcu_va = panthor_kernel_bo_gpuva(kbo) + *offset;
	*offset += cache_line;
	**cpu_addr = init;

	return 0;
}

static int _patch_section_data_addr(struct panthor_device *ptdev, const char *field,
				    u32 mcu_va, u32 val)
{
	u32 *const addr = iface_fw_to_section_data_addr(ptdev, mcu_va);

	if (!addr) {
		drm_err(&ptdev->base, "Invalid trace buffer address %s=0x%x", field, mcu_va);
		return -EINVAL;
	}

	*addr = val;
	return 0;
}

#define patch_section_data_addr(_ptdev, _mcu_va, _val) \
	_patch_section_data_addr(_ptdev, #_mcu_va, _mcu_va, _val)

static int panthor_fw_patch_data_buffer(struct panthor_device *ptdev,
					struct panthor_fw_section *section,
					size_t num_pages, u32 enable_mask,
					struct panthor_kernel_bo *ptr_kbo,
					u64 *offset)
{
	u32 insert_gpu_va, extract_gpu_va;
	struct panthor_fw_section_data_buffer *tbuf;
	int ret = 0;

	if (!section || !ptdev || !ptr_kbo || !offset)
		return -EINVAL;

	tbuf = (struct panthor_fw_section_data_buffer *)(section->data);
	if (!tbuf)
		return -EINVAL;

	tbuf->size_bytes = num_pages << PAGE_SHIFT;

	/* Allocate the actual data buffer */
	section->mem = panthor_kernel_bo_create(ptdev, panthor_fw_vm(ptdev),
						tbuf->size_bytes, 0, 0,
						DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
						DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED,
						PANTHOR_VM_KERNEL_AUTO_VA,
						section->name ? : "fw_section_patch");

	if (IS_ERR(section->mem)) {
		ret = PTR_ERR(section->mem);
		section->mem = NULL;
		return ret;
	}

	ret = panthor_kernel_bo_vmap(section->mem);
	if (ret)
		goto free_tbuf_kbo;

	ret = reserve_fw_header_ptrs(ptdev, ptr_kbo, offset, &tbuf->insert_cpu_va,
				     &insert_gpu_va, 0);
	if (ret)
		goto free_tbuf_kbo;

	ret = reserve_fw_header_ptrs(ptdev, ptr_kbo, offset, &tbuf->extract_cpu_va,
				     &extract_gpu_va, 0);
	if (ret)
		goto free_tbuf_kbo;

	ret = patch_section_data_addr(ptdev, tbuf->hdr.size_address, num_pages << PAGE_SHIFT);
	if (ret)
		goto free_tbuf_kbo;

	ret = patch_section_data_addr(ptdev, tbuf->hdr.insert_address, insert_gpu_va);
	if (ret)
		goto free_tbuf_kbo;

	ret = patch_section_data_addr(ptdev, tbuf->hdr.extract_address, extract_gpu_va);
	if (ret)
		goto free_tbuf_kbo;

	ret = patch_section_data_addr(ptdev, tbuf->hdr.data_address,
				      panthor_kernel_bo_gpuva(section->mem));
	if (ret)
		goto free_tbuf_kbo;

	ret = patch_section_data_addr(ptdev, tbuf->hdr.trace_enable_address,
				      enable_mask);
	if (ret)
		goto free_tbuf_kbo;

	if (tbuf->hdr.trace_enable_entry_count > BITS_PER_TYPE(u32))
		drm_warn(&ptdev->base,
				"Section %s supports %d enable bits (%lu currently unaddressable)",
			 section->name, tbuf->hdr.trace_enable_entry_count,
			 tbuf->hdr.trace_enable_entry_count - BITS_PER_TYPE(u32));

	return ret;

free_tbuf_kbo:
	panthor_kernel_bo_destroy(section->mem);
	section->mem = NULL;

	return ret;
}

static int panthor_fw_timeline_init(struct panthor_device *ptdev,
				    struct panthor_kernel_bo *ptr_kbo,
				    u64 *offset)
{
	struct panthor_fw_section *timeline = ptdev->fw->timeline_section;
	const size_t num_pages = 128;
	const u32 enable_mask = 0; /* FW tracepoints are dynamically enabled */

	if (!timeline) {
		drm_info(&ptdev->base, "No fw tracepoint header, skipping initialization");
		return 0;
	}

	scoped_guard(rwsem_write, &ptdev->fw_trace.mask_lock) {
		ptdev->fw_trace.mask = enable_mask;
	}

	return panthor_fw_patch_data_buffer(ptdev, timeline, num_pages, enable_mask,
					    ptr_kbo, offset);
}

static int panthor_fw_gpu_metrics_init(struct panthor_device *ptdev,
				    struct panthor_kernel_bo *ptr_kbo,
				    u64 *offset)
{
	struct panthor_fw_section *gpu_metrics = ptdev->fw->gpu_metrics_section;
	const size_t num_pages = 16;
	const u32 enable_mask = U32_MAX;

	if (!gpu_metrics) {
		drm_info(&ptdev->base, "No gpu_metrics header, skipping initialization");
		return 0;
	}

	return panthor_fw_patch_data_buffer(ptdev, gpu_metrics, num_pages, enable_mask,
					    ptr_kbo, offset);
}

static void fwlog_auto_emit_work(struct work_struct *work);

static int panthor_fw_log_init(struct panthor_device *ptdev,
			       struct panthor_kernel_bo *ptr_kbo,
			       u64 *offset)
{
	struct panthor_fw_section *fwlog = ptdev->fw->fwlog.data;
	struct panthor_fw_section *verbosity = ptdev->fw->fwlog.verbosity;
	const size_t num_pages = panthor_fw_log_pages;
	struct panthor_fw_section_cfg *cfg =
		verbosity ? verbosity->data : NULL;
	const u32 enable_mask = U32_MAX;
	u32 *config_address;
	int ret;

	if (!fwlog) {
		drm_info(&ptdev->base, "No fwlog header, skipping initialization");
		return 0;
	}

	if (!panthor_fw_log_enable) {
		drm_info(&ptdev->base, "fwlog not enabled, skipping patching.");
		return 0;
	}

	ptdev->fw->fwlog.wq = alloc_workqueue("panthor-fw-auto-emit", 0, 1);
	if (!ptdev->fw->fwlog.wq) {
		drm_err(&ptdev->base, "Could not allocate auto-emit wq!");
		return -EINVAL;
	}

	INIT_DELAYED_WORK(&ptdev->fw->fwlog.emit_work, fwlog_auto_emit_work);

	ret = panthor_fw_patch_logging_calls(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "fwlog patching failed, err = %d", ret);
		return ret;
	}

	ret = panthor_fw_patch_data_buffer(ptdev, fwlog, num_pages, enable_mask,
					   ptr_kbo, offset);
	if (ret)
		return ret;

	if (!cfg) {
		drm_info(&ptdev->base, "No fwlog verbosity control enabled.");
		return 0;
	}

	config_address = iface_fw_to_section_data_addr(ptdev, cfg->hdr.address);

	if (!config_address) {
		drm_err(&ptdev->base, "Invalid fwlog verbosity config address 0x%x",
			cfg->hdr.address);
		return -EINVAL;
	}

	/* Configure log verbosity to max. If the fwlog is enabled, this
	 * then allows for logs to be emitted from early boot.
	 */
	*config_address = cfg->hdr.max;

	return 0;
}

/**
 * panthor_fw_init_page_fault_counter() - Initialise the page fault counter
 *
 * Set the GPU address of the page fault counter's memory location in the FW iface.
 *
 * @ptdev: Device
 * @ptr_kbo: Kernel BO storing FW extract/insert pointers
 * @offset: address offset where page fault counter is stored
 */
static int panthor_fw_init_page_fault_counter(struct panthor_device *ptdev,
					      struct panthor_kernel_bo *ptr_kbo,
					      u64 *offset)
{
	int ret;
	u32 page_fault_gpu_va;

	if (!ptdev->page_fault_count.ptr_addr) {
		drm_warn(&ptdev->base,
				"Page fault counter section found with zero address - ignoring\n");
		return 0;
	}

	ret = reserve_fw_header_ptrs(ptdev, ptr_kbo, offset, &ptdev->page_fault_count.cpu_va,
				     &page_fault_gpu_va, 0);
	if (ret)
		return ret;

	ret = patch_section_data_addr(ptdev, ptdev->page_fault_count.ptr_addr, page_fault_gpu_va);
	if (ret)
		return ret;

	ptdev->page_fault_count.count = 0;

	return 0;
}

static struct panthor_fw_cfg_info_hdr *
panthor_fw_log_get_cfg_hdr(struct panthor_device *ptdev)
{
	struct panthor_fw_section *section = ptdev->fw->fwlog.verbosity;
	struct panthor_fw_section_cfg *cfg;

	if (!section || !section->data)
		return NULL;

	cfg = section->data;

	return &cfg->hdr;
}

static u32 panthor_fw_log_get_verbosity_min(struct panthor_device *ptdev)
{
	struct panthor_fw_cfg_info_hdr *hdr = panthor_fw_log_get_cfg_hdr(ptdev);

	if (!hdr)
		return 0;

	return hdr->min;
}

static u32 panthor_fw_log_get_verbosity_max(struct panthor_device *ptdev)
{
	struct panthor_fw_cfg_info_hdr *hdr = panthor_fw_log_get_cfg_hdr(ptdev);

	if (!hdr)
		return 0;

	return hdr->max;
}

static struct panthor_kernel_bo *
panthor_fw_log_get_mask_bo(struct panthor_device *ptdev, u32 addr, u64 *offset)
{
	struct panthor_fw_section *cfg_section;
	struct panthor_fw_section_iface *iface;

	cfg_section = panthor_get_fw_image_section(ptdev, addr, sizeof(u32), false);
	if (!cfg_section || !cfg_section->data || !cfg_section->mem)
		return ERR_PTR(-EOPNOTSUPP);

	iface = cfg_section->data;
	if (addr < iface->va.start)
		return ERR_PTR(-ERANGE);

	*offset = addr - iface->va.start;
	if (*offset >= (iface->va.end - iface->va.start))
		return ERR_PTR(-ERANGE);

	return cfg_section->mem;
}

static int panthor_fw_log_get_verbosity_curr(struct panthor_device *ptdev, u32 *verb)
{
	struct panthor_fw_cfg_info_hdr *hdr = panthor_fw_log_get_cfg_hdr(ptdev);
	struct panthor_kernel_bo *bo;
	u64 offset;
	int ret;

	if (!hdr)
		return -EOPNOTSUPP;

	bo = panthor_fw_log_get_mask_bo(ptdev, hdr->address, &offset);
	if (IS_ERR_OR_NULL(bo))
		return bo ? PTR_ERR(bo) : -EINVAL;

	ret = panthor_kernel_bo_vmap(bo);
	if (ret)
		return ret;

	*verb = *(u32 *)(bo->kmap + offset);

	return 0;
}

static int panthor_fw_log_set_verbosity(struct panthor_device *ptdev, u32 verbosity)
{
	struct panthor_fw_cfg_info_hdr *hdr = panthor_fw_log_get_cfg_hdr(ptdev);
	struct panthor_kernel_bo *bo;
	u64 offset;
	int ret;

	if (!hdr)
		return -EOPNOTSUPP;

	bo = panthor_fw_log_get_mask_bo(ptdev, hdr->address, &offset);
	if (IS_ERR_OR_NULL(bo))
		return bo ? PTR_ERR(bo) : -EINVAL;

	if (verbosity < hdr->min || verbosity > hdr->max)
		return -EINVAL;

	ret = panthor_kernel_bo_vmap(bo);
	if (ret)
		return ret;

	*(u32 *)(bo->kmap + offset) = verbosity;

	return 0;
}

static struct panthor_fw_data_buffer_entry_hdr *
panthor_fw_log_get_data_buffer_hdr(struct panthor_device *ptdev)
{
	struct panthor_fw_section *section = ptdev->fw->fwlog.data;
	struct panthor_fw_section_data_buffer *tbuf;

	if (!section || !section->data)
		return NULL;

	tbuf = section->data;

	return &tbuf->hdr;
}

static int panthor_fw_log_get_enable_mask_curr(struct panthor_device *ptdev, u32 *mask)
{
	struct panthor_fw_data_buffer_entry_hdr *hdr = panthor_fw_log_get_data_buffer_hdr(ptdev);
	struct panthor_kernel_bo *bo;
	u64 offset;
	int ret;

	if (!hdr)
		return -EOPNOTSUPP;

	bo = panthor_fw_log_get_mask_bo(ptdev, hdr->trace_enable_address, &offset);
	if (IS_ERR_OR_NULL(bo))
		return bo ? PTR_ERR(bo) : -EINVAL;

	ret = panthor_kernel_bo_vmap(bo);
	if (ret)
		return ret;

	*mask = *(u32 *)(bo->kmap + offset);

	return 0;
}

static int panthor_fw_log_set_enable_mask(struct panthor_device *ptdev, u32 mask)
{
	struct panthor_fw_data_buffer_entry_hdr *hdr = panthor_fw_log_get_data_buffer_hdr(ptdev);
	struct panthor_kernel_bo *bo;
	u64 offset;
	int ret;

	if (!hdr)
		return -EOPNOTSUPP;

	bo = panthor_fw_log_get_mask_bo(ptdev, hdr->trace_enable_address, &offset);
	if (IS_ERR_OR_NULL(bo))
		return bo ? PTR_ERR(bo) : -EINVAL;

	ret = panthor_kernel_bo_vmap(bo);
	if (ret)
		return ret;

	*(u32 *)(bo->kmap + offset) = mask;

	return 0;
}

/**
 * panthor_fw_init_patch_data_buf() - Initialise data buffers and patch their addresses into
 *                      the FW binary
 * @ptdev: Device.
 *
 * Return: 0 on success, error on failure.
 */
static int panthor_fw_init_patch_data_buf(struct panthor_device *ptdev)
{
	struct panthor_kernel_bo *ptr_kbo;
	struct panthor_gem_object *bo;
	u64 ptr_offset = 0;
	int ret = 0;

	/*
	 * Allocate a page for the pointers. Kbase uses two pages - one RW (by
	 * the GPU) for extract pointers, and one GPU-writeable-only page for
	 * the insert pointers. However Panthor does not yet support that
	 * write-only mappings so just use a single page for now.
	 */
	ptr_kbo = panthor_kernel_bo_create(ptdev, panthor_fw_vm(ptdev),
					PAGE_SIZE,
					DRM_PANTHOR_BO_NO_MMAP,
					0,
					DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
					DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED,
					PANTHOR_VM_KERNEL_AUTO_VA, "fw_ptr");

	if (IS_ERR(ptr_kbo))
		return PTR_ERR(ptr_kbo);

	ptdev->fw->data_buf_ptr_kbo = ptr_kbo;

	ret = panthor_kernel_bo_vmap(ptr_kbo);
	if (ret)
		goto free_ptr_kbo;

	ret = panthor_fw_timeline_init(ptdev, ptr_kbo, &ptr_offset);
	if (ret) {
		drm_err(&ptdev->base, "fw timeline init failed, err = %d", ret);
		goto free_ptr_kbo;
	}

	ret = panthor_fw_gpu_metrics_init(ptdev, ptr_kbo, &ptr_offset);
	if (ret) {
		drm_err(&ptdev->base, "fw gpu metrics init failed, err = %d", ret);
		goto free_ptr_kbo;
	}

	ret = panthor_fw_log_init(ptdev, ptr_kbo, &ptr_offset);
	if (ret) {
		drm_err(&ptdev->base, "fw log init failed, err = %d", ret);
		goto free_ptr_kbo;
	}

	ret = panthor_fw_init_page_fault_counter(ptdev, ptr_kbo, &ptr_offset);
	if (ret) {
		drm_err(&ptdev->base, "fw page fault counter init failed, err = %d", ret);
		goto free_ptr_kbo;
	}

	bo = to_panthor_bo(ptr_kbo->obj);
	dma_sync_sgtable_for_device(ptdev->base.dev, bo->dmap.sgt, DMA_TO_DEVICE);

	return ret;

free_ptr_kbo:
	panthor_kernel_bo_destroy(ptr_kbo);
	return ret;
}

static ssize_t panthor_fw_data_buffer_read(struct panthor_fw_section *section,
					   struct panthor_fw_section_data_buffer *tbuf,
					   u8 *data,
					   size_t num_bytes)
{
	u8 *data_cpu_va;
	u32 insert_offset;
	u32 extract_offset;
	ssize_t bytes_copied;

	if (!section || !tbuf || !data)
		return -EINVAL;

	data_cpu_va = section->mem->kmap;
	if (!tbuf->insert_cpu_va || !tbuf->extract_cpu_va)
		return -EINVAL;

	insert_offset = *(tbuf->insert_cpu_va);
	extract_offset = *(tbuf->extract_cpu_va);

	if (insert_offset >= tbuf->size_bytes || extract_offset >= tbuf->size_bytes)
		return -EINVAL;

	if (insert_offset >= extract_offset) {
		bytes_copied = min_t(u32, num_bytes, insert_offset - extract_offset);
		memcpy(data, &data_cpu_va[extract_offset], bytes_copied);
		extract_offset += bytes_copied;
	} else {
		u32 bytes_copied_head, bytes_copied_tail;

		bytes_copied_tail = min_t(u32, num_bytes, tbuf->size_bytes - extract_offset);
		memcpy(data, &data_cpu_va[extract_offset], bytes_copied_tail);

		bytes_copied_head = min_t(u32, num_bytes - bytes_copied_tail, insert_offset);
		memcpy(&data[bytes_copied_tail], data_cpu_va, bytes_copied_head);

		bytes_copied = bytes_copied_head + bytes_copied_tail;
		extract_offset += bytes_copied;
		if (extract_offset >= tbuf->size_bytes)
			extract_offset = bytes_copied_head;
	}

	*(tbuf->extract_cpu_va) = extract_offset;

	return bytes_copied;
}

static ssize_t panthor_fw_data_buffer_read_entry(struct panthor_fw_section *section,
						 u8 delim, size_t max_entry_size,
						 u8 *out_buf, size_t out_size)
{
	u8 *data_cpu_va;
	u32 insert_offset, extract_offset;
	struct panthor_fw_section_data_buffer *tbuf;
	u32 search_bytes, pop_range;
	u32 i;

	if (!section || !out_buf)
		return -EINVAL;

	tbuf = (struct panthor_fw_section_data_buffer *)(section->data);
	if (!tbuf)
		return -EINVAL;

	if (!tbuf->insert_cpu_va || !tbuf->extract_cpu_va)
		return -EINVAL;

	insert_offset = *(tbuf->insert_cpu_va);
	extract_offset = *(tbuf->extract_cpu_va);
	data_cpu_va = section->mem->kmap;

	if (insert_offset >= extract_offset)
		pop_range = insert_offset - extract_offset;
	else
		pop_range = tbuf->size_bytes - extract_offset + insert_offset;

	search_bytes = min(pop_range, max_entry_size);
	search_bytes = min(search_bytes, out_size);

	for (i = 0; i < search_bytes; i++) {
		u32 off = extract_offset + i;

		if (off >= tbuf->size_bytes)
			off -= tbuf->size_bytes;

		out_buf[i] = data_cpu_va[off];

		if (out_buf[i] == delim) {
			i++;
			break;
		}
	}

	extract_offset += i;
	if (extract_offset >= tbuf->size_bytes)
		extract_offset -= tbuf->size_bytes;

	*(tbuf->extract_cpu_va) = extract_offset;

	return i;
}

#define MAX_FWLOG_LEN 256

void panthor_fw_dump_trace_buffer(struct panthor_device *ptdev)
{
	struct panthor_fw_section *section;
	ssize_t nread;
	u8 line[MAX_FWLOG_LEN + 1];

	section = ptdev->fw->fwlog.data;
	if (!section)
		return;

	do {
		nread = panthor_fw_data_buffer_read_entry(section, '\n', MAX_FWLOG_LEN, line,
							  MAX_FWLOG_LEN);

		if (nread < 0) {
			drm_err(&ptdev->base, "Could not read FW logs!");
			return;
		}

		if (!nread)
			return;

		line[nread] = 0;

		pr_err("%s", line);
	} while (nread);
}

static int panthor_data_buffer_debugfs_open(struct inode *in, struct file *file)
{
	struct panthor_device *ptdev = in->i_private;

	file->private_data = ptdev;

	return 0;
}

static ssize_t panthor_data_buffer_debugfs_read(struct file *file,
						char __user *buf, size_t size, loff_t *ppos)
{
	char dump_buf[128];
	ssize_t nread;
	struct panthor_device *ptdev;
	struct panthor_fw_section *section;

	if (!file || !buf || !ppos)
		return -EINVAL;

	ptdev = file->private_data;
	if (!ptdev)
		return -EINVAL;

	if (!ptdev->fw)
		return -EINVAL;

	if (ptdev->fw->fwlog.auto_emit_ms) {
		drm_err(&ptdev->base, "fwlog auto emit configured, cannot manually emit logs!");
		return -EINVAL;
	}

	section = ptdev->fw->fwlog.data;
	if (!section)
		return -EINVAL;

	struct panthor_fw_section_data_buffer *tbuf;

	tbuf = (struct panthor_fw_section_data_buffer *)(section->data);
	if (!tbuf)
		return -EINVAL;

	if (size > tbuf->size_bytes)
		size = tbuf->size_bytes;

	if (size > sizeof(dump_buf))
		size = sizeof(dump_buf);

	nread = panthor_fw_data_buffer_read(section, tbuf, dump_buf, size);

	if (nread < 0) {
		drm_err(&ptdev->base, "Failed to read from data buffer, err = %zd\n", nread);
		return nread;
	}

	if (nread > sizeof(dump_buf))
		return -EINVAL;

	unsigned long not_copied = copy_to_user(buf, dump_buf, nread);

	if (not_copied) {
		drm_err(&ptdev->base, "Failed to copy data buffer data to user space buffer");
		return -EFAULT;
	}

	*ppos += nread;

	return nread;
}

static const struct file_operations data_buffer_debugfs_fops = {
	.owner = THIS_MODULE,
	.open = panthor_data_buffer_debugfs_open,
	.read = panthor_data_buffer_debugfs_read,
};

static int fwlog_verbosity_show(struct seq_file *s, void *unused)
{
	struct panthor_device *ptdev = s->private;
	const u32 verb_max = panthor_fw_log_get_verbosity_max(ptdev);
	const u32 verb_min = panthor_fw_log_get_verbosity_min(ptdev);
	int ret;
	u32 verb_curr;

	ret = panthor_fw_log_get_verbosity_curr(ptdev, &verb_curr);
	if (ret < 0)
		return ret;

	seq_printf(s, "current=0x%x min=0x%x max=0x%x\n", verb_curr,
		   verb_min, verb_max);

	return 0;
}

static int fwlog_verbosity_open(struct inode *inode, struct file *file)
{
	return single_open(file, fwlog_verbosity_show, inode->i_private);
}

static int panthor_fw_trigger_config_update(struct panthor_device *ptdev)
{
	u32 acked;
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface,
		req, ack, GLB_FWCFG_UPDATE);

	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	return panthor_fw_glb_wait_acks(ptdev, GLB_FWCFG_UPDATE, &acked, FW_REQ_TIMEOUT_MS);
}

static ssize_t fwlog_verbosity_write(struct file *file, const char __user *ubuf,
				     size_t len, loff_t *ppos)
{
	struct seq_file *seq = file->private_data;
	struct panthor_device *ptdev = seq->private;
	int ret;
	u32 verb, verb_curr;

	ret = kstrtouint_from_user(ubuf, len, 0, &verb);
	if (ret) {
		drm_err(&ptdev->base, "fwlog req verbosity cannot be parsed, err = %d", ret);
		return ret;
	}

	ret = panthor_fw_log_get_verbosity_curr(ptdev, &verb_curr);
	if (ret)
		return -EOPNOTSUPP;

	if (verb == verb_curr)
		return len;

	ret = panthor_fw_log_set_verbosity(ptdev, verb);
	if (ret) {
		drm_err(&ptdev->base, "fwlog verbosity set failed!");
		return ret;
	}

	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		return ret;

	ret = panthor_fw_trigger_config_update(ptdev);

	pm_runtime_put(ptdev->base.dev);

	if (ret && !panthor_has_gpu_access(ptdev))
		ret = 0;

	return ret ? : len;
}

static const struct file_operations fwlog_verbosity_fops = {
	.owner	 = THIS_MODULE,
	.open	 = fwlog_verbosity_open,
	.read	 = seq_read,
	.write	 = fwlog_verbosity_write,
	.llseek	 = seq_lseek,
	.release = single_release,
};

static int fwlog_enable_mask_get(void *data, u64 *mask)
{
	struct panthor_device *ptdev = data;
	u32 curr_mask;
	int ret;

	ret = panthor_fw_log_get_enable_mask_curr(ptdev, &curr_mask);
	if (ret)
		return ret;

	*mask = curr_mask;

	return 0;
}

static int fwlog_enable_mask_set(void *data, u64 mask)
{
	struct panthor_device *ptdev = data;
	int ret;

	if (upper_32_bits(mask))
		return -ERANGE;

	ret = panthor_fw_log_set_enable_mask(ptdev, lower_32_bits(mask));
	if (ret)
		return ret;

	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		return ret;

	ret = panthor_fw_trigger_config_update(ptdev);

	pm_runtime_put(ptdev->base.dev);

	if (ret && !panthor_has_gpu_access(ptdev))
		ret = 0;

	return ret;
}

DEFINE_DEBUGFS_ATTRIBUTE(fwlog_enable_mask_ops, fwlog_enable_mask_get,
			 fwlog_enable_mask_set, "0x%llx\n");

static int fwlog_auto_emit_get(void *data, u64 *auto_emit_ms)
{
	struct panthor_device *ptdev = data;

	*auto_emit_ms = ptdev->fw->fwlog.auto_emit_ms;

	return 0;
}

static int fwlog_auto_emit_set(void *data, u64 auto_emit_ms)
{
	struct panthor_device *ptdev = data;
	struct panthor_fw *fw = ptdev->fw;

	if (auto_emit_ms == ptdev->fw->fwlog.auto_emit_ms) {
		drm_info(&ptdev->base, "Auto-emit set to same value, skipping.");
		return 0;
	}

	if (!auto_emit_ms) {
		drm_info(&ptdev->base, "Auto-emit set to 0, disabling.");
		cancel_delayed_work_sync(&ptdev->fw->fwlog.emit_work);
	} else if (!delayed_work_pending(&fw->fwlog.emit_work)) {
		queue_delayed_work(fw->fwlog.wq, &fw->fwlog.emit_work,
				msecs_to_jiffies(auto_emit_ms));
	}

	ptdev->fw->fwlog.auto_emit_ms = auto_emit_ms;

	return 0;
}

static void fwlog_auto_emit_work(struct work_struct *work)
{
	struct panthor_fw *fw = container_of(to_delayed_work(work), struct panthor_fw,
					     fwlog.emit_work);
	ssize_t nread;
	struct panthor_device *ptdev = fw->irq.ptdev;
	struct panthor_fw_section *section;
	u8 line[MAX_FWLOG_LEN + 1];

	section = fw->fwlog.data;
	if (!section) {
		drm_err(&ptdev->base, "No fwlog section.");
		return;
	}

	struct panthor_fw_section_data_buffer *tbuf;

	tbuf = (struct panthor_fw_section_data_buffer *)(section->data);
	if (!tbuf) {
		drm_err(&ptdev->base, "No fwlog data buffer.");
		return;
	}

	struct drm_printer pr = drm_info_printer(ptdev->base.dev);

	do {
		nread = panthor_fw_data_buffer_read_entry(section, '\n', MAX_FWLOG_LEN, line,
							  MAX_FWLOG_LEN);

		if (nread < 0) {
			drm_err(&ptdev->base, "Could not read FW logs!");
			break;
		}

		if (!nread)
			break;

		line[nread] = 0;

		drm_printf(&pr, "fwlog: %s", line);
	} while (nread);

	queue_delayed_work(fw->fwlog.wq, &fw->fwlog.emit_work,
			 msecs_to_jiffies(fw->fwlog.auto_emit_ms));
}

DEFINE_DEBUGFS_ATTRIBUTE(fwlog_auto_emit_ops, fwlog_auto_emit_get,
			 fwlog_auto_emit_set, "%llu\n");

void panthor_fw_debugfs_init(struct drm_minor *minor)
{
	struct drm_device *drm = minor->dev;
	struct panthor_device *ptdev = to_panthor_device(drm);

	ptdev->fw->fwlog.root = debugfs_create_dir("fwlog", minor->debugfs_root);

	debugfs_create_file("log", 0444, ptdev->fw->fwlog.root, minor->dev,
			    &data_buffer_debugfs_fops);
	debugfs_create_file("verbosity", 0644, ptdev->fw->fwlog.root, minor->dev,
			     &fwlog_verbosity_fops);
	debugfs_create_file("enable_mask", 0644, ptdev->fw->fwlog.root, minor->dev,
			    &fwlog_enable_mask_ops);
	debugfs_create_file("auto_emit_ms", 0644, ptdev->fw->fwlog.root, minor->dev,
			    &fwlog_auto_emit_ops);
}

static void panthor_fw_log_term(struct panthor_device *ptdev)
{
	if (!panthor_fw_log_enable)
		return;

	cancel_delayed_work_sync(&ptdev->fw->fwlog.emit_work);

	destroy_workqueue(ptdev->fw->fwlog.wq);
}

static void panthor_job_irq_handler(struct panthor_device *ptdev, u32 status)
{
	bool old_fw_state;

	trace_panthor_device_generic_work_guard(ptdev, "fw", "job_irq_handler");

	old_fw_state = ptdev->fw->booted;

	if (!ptdev->fw->booted && (status & JOB_INT_GLOBAL_IF))
		ptdev->fw->booted = true;

	/* Skip on first boot */
	if (old_fw_state) {
		if (ptdev->fw->iface_ops->glb_event_is_fatal(ptdev))
			panthor_fw_set_hanged(ptdev, true);
	}

	wake_up_all(&ptdev->fw->req_waitqueue);

	/* If the FW is not booted, don't process IRQs, just flag the FW as booted. */
	if (!ptdev->fw->booted)
		return;

	/* Clear interrupts before processing FW events.
	 * Otherwise clearing JOB_IRQ might clear new FW events
	 * which might be triggered by FW event handlers.
	 */
	gpu_write(ptdev, JOB_IRQ_REG(ptdev, JOB_INT_CLEAR), status);

	panthor_sched_report_fw_events(ptdev, status);

	panthor_perf_report_irq(ptdev, status);
}
PANTHOR_IRQ_HANDLER(job, JOB, panthor_job_irq_handler);

static int panthor_fw_start(struct panthor_device *ptdev)
{
	bool timedout = false;

	trace_panthor_device_fw_start(ptdev);

	ptdev->fw->booted = false;
	panthor_job_irq_enable_events(&ptdev->fw->irq, ~0);
	panthor_job_irq_resume(&ptdev->fw->irq);
	gpu_write(ptdev, MCU_CTRL_REG(ptdev, MCU_CONTROL), MCU_CONTROL_AUTO);

	if (!wait_event_timeout(ptdev->fw->req_waitqueue,
				ptdev->fw->booted,
				msecs_to_jiffies(FW_BOOT_TIMEOUT_MS))) {
		if (!ptdev->fw->booted &&
		    !(gpu_read(ptdev, JOB_IRQ_REG(ptdev, JOB_INT_RAWSTAT)) & JOB_INT_GLOBAL_IF))
			timedout = true;
	}

	if (timedout) {
		const char *status_str = panthor_fw_mcu_status(ptdev);

		drm_err(&ptdev->base, "Failed to boot MCU (status=%s)",	status_str);
		trace_panthor_device_fw_start_failed(ptdev);
		return -ETIMEDOUT;
	}

	panthor_fw_set_hanged(ptdev, false);

	trace_panthor_device_fw_enabled(ptdev);
	return 0;
}

static void panthor_fw_stop(struct panthor_device *ptdev)
{
	u32 status;

	trace_panthor_device_fw_stop(ptdev);

	gpu_write(ptdev, MCU_CTRL_REG(ptdev, MCU_CONTROL), MCU_CONTROL_DISABLE);
	if (gpu_read_poll_timeout_atomic(ptdev, MCU_CTRL_REG(ptdev, MCU_STATUS), status,
					 status == MCU_STATUS_DISABLED, 10, FW_STOP_TIMEOUT_US)) {
		drm_err(&ptdev->base, "Failed to stop MCU");
		trace_panthor_device_fw_stop_failed(ptdev);
		return;
	}
	trace_panthor_device_fw_disabled(ptdev);
}

/**
 * panthor_fw_pre_reset() - Call before a reset.
 * @ptdev: Device.
 * @on_hang: true if the reset was triggered on a GPU hang.
 *
 * If the reset is not triggered on a hang, we try to gracefully halt the
 * MCU, so we can do a fast-reset when panthor_fw_post_reset() is called.
 */
void panthor_fw_pre_reset(struct panthor_device *ptdev, bool on_hang)
{
	/* Make sure we won't be woken up by a ping. */
	cancel_delayed_work_sync(&ptdev->fw->watchdog.ping_work);

	panthor_fw_suspend_trace(ptdev);

	ptdev->fw->fast_reset = false;

	if (ptdev->fw->iface_ops->pre_reset)
		ptdev->fw->iface_ops->pre_reset(ptdev, on_hang);

	panthor_fw_stop(ptdev);
	panthor_gpu_metrics_suspend(ptdev);

	panthor_job_irq_suspend(&ptdev->fw->irq);
	panthor_sched_cancel_fw_events_work(ptdev);
}

/**
 * panthor_fw_post_reset() - Call after a reset.
 * @ptdev: Device.
 *
 * Start the FW. If this is not a fast reset, all FW sections are reloaded to
 * make sure we can recover from a memory corruption.
 *
 * Return: 0 on success, error on failure.
 */
int panthor_fw_post_reset(struct panthor_device *ptdev)
{
	int ret;

	/* Post reset, update the SW state for DOORBELL_MIRROR interrupt which should
	 * be in the disabled state.
	 */
	panthor_gpu_clear_db_mirror_enabled(ptdev);

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED)) {
		/* Make the MCU VM active. */
		ret = panthor_vm_active(ptdev->fw->vm);
		if (ret)
			goto fail_out;
	}

	/* If this is a fast reset, try to start the MCU without reloading
	 * the FW sections. If it fails, go for a full reset.
	 */
	if (ptdev->fw->fast_reset) {
		ptdev->fw->iface_ops->mcu_set_active(ptdev);
		ret = panthor_fw_start(ptdev);
		if (!ret)
			goto out;

		/* Forcibly reset the MCU and force a slow reset, so we get a
		 * fresh boot on the next panthor_fw_start() call.
		 */
		panthor_fw_stop(ptdev);
		ptdev->fw->fast_reset = false;
		drm_err(&ptdev->base, "FW fast reset failed, trying a slow reset");

		if (ptdev->fw->iface_ops->post_reset)
			ptdev->fw->iface_ops->post_reset(ptdev);

		ret = panthor_vm_flush_all(ptdev->fw->vm);
		if (ret) {
			drm_err(&ptdev->base, "FW slow reset failed (couldn't flush FW's AS l2cache)");
			goto fail_out;
		}
	}

	/* Reload all sections, including RO ones. We're not supposed
	 * to end up here anyway, let's just assume the overhead of
	 * reloading everything is acceptable.
	 */
	panthor_reload_fw_sections(ptdev, true);

	ret = panthor_fw_start(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "FW slow reset failed (couldn't start the FW )");
		goto fail_out;
	}

out:
	panthor_gpu_metrics_resume(ptdev);
	panthor_fw_resume_trace(ptdev);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	if (panthor_has_gpu_access(ptdev)) {
		drm_WARN(&ptdev->base, !panthor_am_fw_mcu_active(ptdev), "MCU not ACTIVE");
		drm_WARN(&ptdev->base, panthor_gpu_db_disabled(ptdev), "db disabled");
	}
#endif
	/* We must re-initialize the global interface even on fast-reset. */
	ptdev->fw->iface_ops->init_global_iface(ptdev);

	/* Kick the watchdog. */
	mod_delayed_work(ptdev->reset.wq, &ptdev->fw->watchdog.ping_work,
			 msecs_to_jiffies(PING_INTERVAL_MS));

	return 0;

fail_out:
	trace_panthor_device_power_fw_boot_failed(ptdev);
	return ret;
}

/**
 * struct fw_timeline_state - data needed for parsing timeline events
 */
struct fw_timeline_state {
	/** @ptdev: Device from where events are coming. */
	struct panthor_device *ptdev;
	/** @next_event_id_valid: Is next_event_id valid? */
	bool next_event_id_valid;
	/** @overflow: Is buffer completely filled? */
	bool overflow;
	/** @next_event_id: Expected id of the next event. */
	u16 next_event_id;
};

__printf(5, 6) static void csffw_emit_generic_marker(struct fw_timeline_state *state, char *buf,
		size_t size, u16 msg_id, const char *fmt, ...)
{
	va_list args;
	int i;

	va_start(args, fmt);
	i = vscnprintf(buf, size, fmt, args);
	va_end(args);

	WARN_ONCE(i == size - 1,
			"formatting of csffw message with msg_id=%d doesn't fit into temporary buffer, truncating",
			msg_id);

	trace_panthor_device_generic_marker(state->ptdev, "csffw_timeline", buf);
}

#include "panthor_fw_csffw_tl_emit.h"

static size_t fw_consume_event(struct fw_timeline_state *state, const char *buf, size_t len)
{
	if (len < 4)
		return 0;
	u32 event_header = *(const u32 *)buf;
	u16 event_id = event_header & 0xffff;
	u16 event_size = event_header >> 16;
	/* FW adds 4 padding bytes + alignment padding between events */
	u16 padded_size = ALIGN(event_size + 4, 4);

	buf += 4;

	if (len < padded_size)
		return 0;

	if (event_id != 0 && state->next_event_id_valid && state->next_event_id != event_id)
		state->overflow = true;
	else
		fw_parse_event(state, buf, event_size);

	state->next_event_id_valid = true;
	state->next_event_id = event_id + 1;
	/* event_id == 0 happens only once, on wraparound next id is 1 */
	if (state->next_event_id == 0)
		state->next_event_id = 1;

	return padded_size;
}

static int fw_consume_events(struct fw_timeline_state *state, const char *buf, size_t len)
{
	size_t all = 0, consumed;

	do {
		consumed = fw_consume_event(state, buf, len);

		buf += consumed;
		len -= consumed;
		all += consumed;
	} while (consumed > 0 && !state->overflow);

	return all;
}

/**
 * fw_trace_fn() - TODO docs
 * @arg: pointer to struct panthor_device that spawned this thread function.
 *
 * TODO more detailed docs
 *
 * Return: 0 on success, error on failure.
 */
static int fw_trace_fn(void *arg)
{
	const size_t trace_buf_size = PAGE_SIZE;
	char *trace_buf;
	ssize_t nread;
	struct panthor_device *ptdev = arg;
	struct panthor_fw_section *section;
	struct panthor_fw_section_data_buffer *tbuf;
	size_t off = 0;
	struct fw_timeline_state state;
	int ret = 0;

	if (!ptdev || !ptdev->fw)
		return -EINVAL;

	section = ptdev->fw->timeline_section;
	if (!section)
		return -EINVAL;

	tbuf = (struct panthor_fw_section_data_buffer *)(section->data);
	if (!tbuf)
		return -EINVAL;

	trace_buf = kzalloc(trace_buf_size, GFP_KERNEL);
	if (!trace_buf)
		return -ENOMEM;

	state.ptdev = ptdev;
	state.next_event_id_valid = false;
	state.overflow = false;
	state.next_event_id = 0;

	while (!kthread_should_stop()) {
		nread = panthor_fw_data_buffer_read(section, tbuf, trace_buf + off,
						    trace_buf_size - off);

		if (nread < 0) {
			drm_err(&ptdev->base,
				"Failed to read from data buffer, err = %zd\n", nread);
			ret = nread;
			goto cleanup_trace_buf;
		}

		if (nread == 0) {
			usleep_range_idle(500, 1000);
			continue;
		}

		nread += off;

		size_t consumed = fw_consume_events(&state, trace_buf, nread);

		if (consumed != nread) {
			memmove(&trace_buf[0], &trace_buf[consumed], nread - consumed);
			off = nread - consumed;
		} else {
			off = 0;
		}

		if (state.overflow) {
			drm_err(&ptdev->base, "CSFFW overflow, dropping whole buffer\n");
			*(tbuf->extract_cpu_va) = *(tbuf->insert_cpu_va);
			state.overflow = false;
			state.next_event_id_valid = false;
			off = 0;
		}
	}
cleanup_trace_buf:
	kfree(trace_buf);
	return ret;
}

bool panthor_fw_trace_is_active(struct panthor_device *ptdev)
{
	guard(rwsem_read)(&ptdev->fw_trace.mask_lock);
	return ptdev->fw_trace.mask > 0;
}

/**
 * panthor_fw_update_trace_mask() - Updates the FW trace enable mask and sends
 *                                  a FIRMWARE_CONFIG_UPDATE to the firmware
 * @ptdev: The device to update the FW trace enable mask for
 * @mask: The mask to apply
 *
 * The rw_semaphore ptdev->fw_trace.mask_lock MUST be held for writing
 *
 * Return: 0 on success, error on failure.
 */
static int panthor_fw_update_trace_mask(struct panthor_device *ptdev, u32 mask)
{
	int cookie, ret;
	u32 curr_mask, *mask_ptr;
	struct panthor_fw_section *section;
	struct panthor_fw_section_data_buffer *tbuf;
	struct panthor_kernel_bo *bo;
	struct panthor_gem_object *gem;
	bool was_mapped;

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return -EBUSY;

	lockdep_assert_held_write(&ptdev->fw_trace.mask_lock);

	ptdev->fw_trace.mask = mask;

	if (!ptdev->fw->iface_ops->toggle_fwcfg_update) {
		ret = -EINVAL;
		goto drm_exit;
	}

	section = ptdev->fw->timeline_section;
	if (!section) {
		ret = -EINVAL;
		goto drm_exit;
	}

	tbuf = (struct panthor_fw_section_data_buffer *)(section->data);
	if (!tbuf) {
		ret = -EINVAL;
		goto drm_exit;
	}

	mask_ptr = iface_fw_to_section_cpu_addr(ptdev,
						tbuf->hdr.trace_enable_address,
						&bo,
						&was_mapped);
	if (!bo) {
		ret = -EIO;
		goto drm_exit;
	}

	gem = to_panthor_bo(bo->obj);
	if (!gem->dmap.sgt) {
		ret = -EIO;
		goto unmap_out;
	}

	curr_mask = *mask_ptr;
	if (curr_mask == mask) {
		ret = 0;
		goto unmap_out;
	}

	*mask_ptr = mask;
	dma_sync_sgtable_for_device(ptdev->base.dev, gem->dmap.sgt, DMA_TO_DEVICE);

	ret = ptdev->fw->iface_ops->toggle_fwcfg_update(ptdev);

unmap_out:
	if (was_mapped)
		panthor_kernel_bo_vunmap(bo);
drm_exit:
	drm_dev_exit(cookie);

	return ret;
}

/**
 * panthor_fw_set_trace_mask() - Sets the FW tracepoint enable mask
 * to include the new mask
 * @ptdev: The device to update the tracepoint mask for
 * @mask: The mask to include
 *
 * Bits set within the included mask will be set in the resultant mask, and
 * those not set will retain their previous value.
 *
 * Return: 0 on success, error on failure.
 */
int panthor_fw_set_trace_mask(struct panthor_device *ptdev, u32 mask)
{
	guard(rwsem_write)(&ptdev->fw_trace.mask_lock);
	return panthor_fw_update_trace_mask(ptdev, mask | ptdev->fw_trace.mask);
}

/**
 * panthor_fw_unset_trace_mask() - Unsets the FW tracepoint enable mask
 * to exclude the new mask
 * @ptdev: The device to update the tracepoint mask for
 * @mask: The mask to exclude
 *
 * Bits set within the included mask will NOT be set in the resultant mask, and
 * those not set will retain their previous value.
 *
 * Return: 0 on success, error on failure.
 */
int panthor_fw_unset_trace_mask(struct panthor_device *ptdev, u32 mask)
{
	guard(rwsem_write)(&ptdev->fw_trace.mask_lock);
	return panthor_fw_update_trace_mask(ptdev, ~mask & ptdev->fw_trace.mask);
}

/**
 * panthor_fw_enable_trace() - Enable the FW tracepoints
 * @ptdev: Device.
 *
 * This function enables a kthread which polls the FW trace buffer for any new
 * FW tracepoints which can be outputted to the user space via ftrace.
 *
 * Note: If FW tracing is already enabled this function will do nothing.
 *
 * Return: 0 on success, error on failure.
 */
int panthor_fw_enable_trace(struct panthor_device *ptdev)
{
	struct task_struct *task;

	if (ptdev->fw_trace.task)
		return 0;

	task = kthread_create(fw_trace_fn, ptdev, "panthor-fw-trace");
	if (IS_ERR(task))
		return -EINVAL;

	ptdev->fw_trace.task = get_task_struct(task);
	wake_up_process(task);
	return 0;
}

/**
 * panthor_fw_disable_trace() - Disable FW tracepoints
 * @ptdev: Device.
 *
 * This function stops the kthread which polls the FW trace buffer
 *
 * Note: If FW tracing is already disabled this function will do nothing.
 */
void panthor_fw_disable_trace(struct panthor_device *ptdev)
{
	struct task_struct *task = ptdev->fw_trace.task;

	if (!task)
		return;

	kthread_stop(task);
	ptdev->fw_trace.task = NULL;
	put_task_struct(task);
}

/**
 * panthor_fw_suspend_trace() - Suspends the FW tracepoints
 * @ptdev: Device.
 */
void panthor_fw_suspend_trace(struct panthor_device *ptdev)
{
	panthor_fw_disable_trace(ptdev);
}

/**
 * panthor_fw_resume_trace() - Resumes FW tracepoints
 * @ptdev: Device.
 */
void panthor_fw_resume_trace(struct panthor_device *ptdev)
{
	/* The applied trace mask may have been removed by
	 * panthor_reload_fw_sections when the GPU was suspended
	 * so call panthor_fw_set_trace_mask to ensure that the
	 * trace mask is set corretly
	 */
	panthor_fw_set_trace_mask(ptdev, ptdev->fw_trace.mask);
	panthor_fw_enable_trace(ptdev);
}

static void panthor_fw_destroy_memory_sections(struct panthor_device *ptdev)
{
	struct panthor_fw_section *section;

	list_for_each_entry(section, &ptdev->fw->sections, node) {
		switch (section->type) {
		case CSF_FW_BINARY_ENTRY_TYPE_IFACE:
			if (section->flags & CSF_FW_BINARY_IFACE_ENTRY_FULLY_BACKED) {
				struct panthor_fw_section_iface *iface = section->data;

				panthor_vm_unmap_range(ptdev->fw->vm,
						       iface->va.start,
						       iface->va.end - iface->va.start);
			}
			fallthrough;
		case CSF_FW_BINARY_ENTRY_TYPE_DATA_BUFFER:
			panthor_kernel_bo_destroy(section->mem);
			section->mem = NULL;
			break;
		default:
			break;
		}
	}
}

/**
 * panthor_gpu_metrics_read() - read GPU metric events from FW
 * @ptdev: pointer to struct panthor_device.
 *
 * Return: the number of bytes available in the buffer or -errno if failed
 */
ssize_t panthor_gpu_metrics_read(struct panthor_device *ptdev)
{
	struct panthor_gpu_metrics_data *data = &ptdev->gpu_metrics->data;
	struct panthor_fw_section *section;
	struct panthor_fw_section_data_buffer *data_buf;
	ssize_t nread;

	if (!ptdev->gpu_metrics->task)
		return 0;

	section = ptdev->fw->gpu_metrics_section;
	data_buf = (struct panthor_fw_section_data_buffer *)(section->data);

	nread =	panthor_fw_data_buffer_read(section, data_buf,
					    data->data + data->off,
					    sizeof(data->data) - data->off);

	if (nread < 0) {
		drm_err(&ptdev->base,
			"Failed to read from data buffer, err = %zd\n", nread);
		return nread;
	}

	if (nread == 0)
		return 0;

	data->off += nread;

	return data->off;
}

/**
 * panthor_gpu_metrics_reset() - reset GPU metrics raw data state
 * @ptdev: pointer to struct panthor_device.
 */
void panthor_gpu_metrics_reset(struct panthor_device *ptdev)
{
	struct panthor_fw_section *section = ptdev->fw->gpu_metrics_section;
	struct panthor_fw_section_data_buffer *data_buf =
		(struct panthor_fw_section_data_buffer *)(section->data);
	struct panthor_gpu_metrics_data *data = &ptdev->gpu_metrics->data;

	*(data_buf->extract_cpu_va) = *(data_buf->insert_cpu_va);
	data->off = 0;
}

/**
 * panthor_gpu_metrics_fn() - GPU metrics thread main entry
 * @arg: pointer to struct panthor_device that spawned this thread function.
 *
 * Periodically drains the GPU metrics buffer.
 *
 * Return: 0 on success, -errno on failure.
 */
int panthor_gpu_metrics_fn(void *arg)
{
	struct panthor_device *ptdev = arg;
	struct panthor_fw_section *section;

	/* Note: ptdev->fw and ptdev->fw->gpu_metrics_section
	 * must be not NULL because they are needed later.
	 */
	if (!ptdev || !ptdev->fw)
		return -EINVAL;

	section = ptdev->fw->gpu_metrics_section;
	if (!section || !section->data)
		return -EINVAL;

	return panthor_gpu_metrics_kthread(ptdev);
}

/**
 * panthor_fw_unplug() - Called when the device is unplugged.
 * @ptdev: Device.
 *
 * This function must make sure all pending operations are flushed before
 * will release device resources, thus preventing any interaction with
 * the HW.
 *
 * If there is still FW-related work running after this function returns,
 * they must use drm_dev_{enter,exit}() and skip any HW access when
 * drm_dev_enter() returns false.
 */
void panthor_fw_unplug(struct panthor_device *ptdev)
{
	cancel_delayed_work_sync(&ptdev->fw->watchdog.ping_work);

	panthor_fw_disable_trace(ptdev);

	if (!IS_ENABLED(CONFIG_PM) || pm_runtime_active(ptdev->base.dev)) {
		/* Make sure the IRQ handler cannot be called after this point. */
		if (ptdev->fw->irq.irq)
			panthor_job_irq_suspend(&ptdev->fw->irq);

		/*
		 * Make sure any FW event work triggered by the IRQ handler
		 * is cancelled before the FW interfaces are unmapped.
		 */
		panthor_sched_cancel_fw_events_work(ptdev);

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
		if (ptdev->fw->iface_ops->wait_mcu_active(ptdev)) {
			ptdev->fw->iface_ops->halt_mcu(ptdev);
			if (ptdev->fw->iface_ops->wait_mcu_halted(ptdev))
				drm_warn(&ptdev->base, "Failed to halt MCU on unplug");
		}
#endif

		panthor_fw_stop(ptdev);
	}

	/* We intentionally don't call panthor_vm_idle() and let
	 * panthor_mmu_unplug() release the AS we acquired with
	 * panthor_vm_active() so we don't have to track the VM active/idle
	 * state to keep the active_refcnt balanced.
	 */
	if (ptdev->fw->iface_ops->free_ifaces)
		ptdev->fw->iface_ops->free_ifaces(ptdev);

	panthor_fw_log_term(ptdev);

	panthor_kernel_bo_destroy(ptdev->fw->glb_user_output_block_kbo);
	ptdev->fw->glb_user_output_block_kbo = NULL;
	panthor_fw_destroy_memory_sections(ptdev);

	panthor_kernel_bo_destroy(ptdev->fw->data_buf_ptr_kbo);
	ptdev->fw->data_buf_ptr_kbo = NULL;

	panthor_fw_free_dummy_csg_priv_page(ptdev);
	panthor_vm_put(ptdev->fw->vm);

	if (!IS_ENABLED(CONFIG_PM) || pm_runtime_active(ptdev->base.dev))
		ptdev->hw->ops.l2_power_off(ptdev);
}

void panthor_fw_mcu_status_changed(struct panthor_device *ptdev)
{
	wake_up_all(&ptdev->fw->req_waitqueue);
}

static void panthor_fw_ping(struct panthor_device *ptdev)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack, GLB_PING);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
}

static void panthor_fw_ping_work(struct work_struct *work)
{
	struct panthor_fw *fw = container_of(work, struct panthor_fw, watchdog.ping_work.work);
	struct panthor_device *ptdev = fw->irq.ptdev;

	if (panthor_device_reset_is_pending(ptdev) || panthor_fw_is_hanging(ptdev))
		return;

	if (ptdev->fw->iface_ops->toggle_ping_req(ptdev)) {
		struct panthor_reset_info reason;

		panthor_reset_info_init(&reason);
		reason.print = panthor_dev_coredump_puts;
		reason.data = "FW ping timeout";

		drm_err(&ptdev->base, "FW ping timeout, scheduling a reset");
		panthor_device_schedule_reset_with_reason(ptdev, &reason);
	} else {
		mod_delayed_work(ptdev->reset.wq, &fw->watchdog.ping_work,
				 msecs_to_jiffies(PING_INTERVAL_MS));
	}
}

static void panthor_fw_init_iface_fops(struct panthor_device *ptdev)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
		panthor_am_fw_init_iface_ops(ptdev);
#else
		panthor_csf_fw_init_iface_ops(ptdev);
#endif
}

/**
 * panthor_fw_init() - Initialize FW related data.
 * @ptdev: Device.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_fw_init(struct panthor_device *ptdev)
{
	struct panthor_fw *fw;
	int ret, irq;
	u32 va_bits = ptdev->props->mmu_va_bits;
	u64 full_va_range = 1ull << va_bits;

	fw = drmm_kzalloc(&ptdev->base, sizeof(*fw), GFP_KERNEL);
	if (!fw)
		return -ENOMEM;

	ptdev->fw = fw;
	init_waitqueue_head(&fw->req_waitqueue);
	INIT_LIST_HEAD(&fw->sections);
	INIT_DELAYED_WORK(&fw->watchdog.ping_work, panthor_fw_ping_work);
	ptdev->fw->dummy_csg_priv_kbo = NULL;

	irq = platform_get_irq_byname(to_platform_device(ptdev->base.dev),
				      ptdev->hw->map.job_irq.name);
	if (irq <= 0)
		return -ENODEV;

	ret = panthor_request_job_irq(ptdev, &fw->irq, irq, 0);
	if (ret) {
		drm_err(&ptdev->base, "failed to request job irq");
		return ret;
	}

	ret = ptdev->hw->ops.l2_power_on(ptdev);
	if (ret)
		return ret;

	fw->vm = panthor_vm_create(ptdev, true,
				   0, full_va_range,
				   CSF_MCU_SHARED_REGION_START,
				   CSF_MCU_SHARED_REGION_SIZE);
	if (IS_ERR(fw->vm)) {
		ret = PTR_ERR(fw->vm);
		fw->vm = NULL;
		goto err_l2_poweroff;
	}

	panthor_fw_init_iface_fops(ptdev);

	ret = panthor_fw_load(ptdev);
	if (ret)
		goto err_fw_load;

	ret = panthor_fw_init_patch_data_buf(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Data buffers patch failed\n");
		goto err_fw_load;
	}

	ret = panthor_fw_allocate_sections(ptdev);
	if (ret)
		goto err_data_buf;

	ret = panthor_fw_active_mcu_vm(ptdev, fw->vm);
	if (ret)
		/* The MMU_unplug deals with the VM disabling */
		goto err_data_buf;

	ret = panthor_fw_start(ptdev);
	if (ret)
		goto err_data_buf;

	ret = ptdev->fw->iface_ops->init_ifaces(ptdev);
	if (ret)
		goto err_fw_stop;

	ptdev->fw->iface_ops->init_global_iface(ptdev);

	/* Kick the watchdog. */
	mod_delayed_work(ptdev->reset.wq, &ptdev->fw->watchdog.ping_work,
			 msecs_to_jiffies(PING_INTERVAL_MS));

	return 0;

err_fw_stop:
	/* Make sure the JOB IRQ handler cannot be called */
	panthor_job_irq_suspend(&ptdev->fw->irq);
	panthor_fw_stop(ptdev);
err_data_buf:
	panthor_kernel_bo_destroy(ptdev->fw->data_buf_ptr_kbo);
	ptdev->fw->data_buf_ptr_kbo = NULL;
err_fw_load:
	panthor_fw_destroy_memory_sections(ptdev);
	panthor_fw_free_dummy_csg_priv_page(ptdev);
	panthor_vm_put(ptdev->fw->vm);
	ptdev->fw->vm = NULL;
err_l2_poweroff:
	ptdev->hw->ops.l2_power_off(ptdev);

	return ret;
}

void panthor_fw_set_hanged(struct panthor_device *ptdev, bool value)
{
	ptdev->fw->hanged = value;
}

bool panthor_fw_is_hanging(struct panthor_device *ptdev)
{
	return ptdev->fw->hanged;
}

int panthor_fw_gpu_suspend(struct panthor_device *ptdev)
{
	KUNIT_STATIC_STUB_REDIRECT(panthor_fw_gpu_suspend, ptdev);
	int ret = 0;
	/* Make sure the ping work doesn't run after GPU suspend */
	cancel_delayed_work_sync(&ptdev->fw->watchdog.ping_work);

	if (ptdev->fw->iface_ops->gpu_suspend)
		ret = ptdev->fw->iface_ops->gpu_suspend(ptdev);

	if (ret) {
		panthor_fw_stop(ptdev);
		panthor_device_schedule_reset(ptdev);
	}

	return ret;
}

int panthor_fw_pmode_exit_wait_event_timeout(struct panthor_device *ptdev)
{
	int ret = 0;

	/* Send PING request to force an exit */
	panthor_fw_ping(ptdev);

	ret = wait_event_timeout(ptdev->fw->req_waitqueue,
			!(gpu_read(ptdev, GPU_CTRL_REG(ptdev, GPU_STATUS)) &
			GPU_STATUS_PROTM_ACTIVE),
			msecs_to_jiffies(500));

	if (!ret) {
		drm_err(&ptdev->base, "Wait for forced protected mode exit timed out");
		panthor_device_schedule_reset(ptdev);
		return -ETIMEDOUT;
	}

	return 0;
}

/* Wait for protm to exit before locking a region
 * if it does not exit in a reasonable amount of time, force exit.
 */
void panthor_fw_pmode_exit_sync(struct panthor_device *ptdev)
{
	u32 status;

	/* Busy-wait (5ms) for FW to exit protected mode on its own */
	if (!gpu_read_poll_timeout_atomic(ptdev, GPU_CTRL_REG(ptdev, GPU_STATUS), status,
					  !(status & GPU_STATUS_PROTM_ACTIVE), 10,
					  GPU_EXIT_PROTM_TIMEOUT_US))
		return;

	panthor_fw_pmode_exit_wait_event_timeout(ptdev);
}

MODULE_FIRMWARE("arm/mali/arch10.8/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch10.10/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch10.12/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch11.8/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch12.8/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch13.8/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch14.8/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch15.0/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch15.8/mali_csffw.bin");
MODULE_FIRMWARE("arm/mali/arch15.14/mali_csffw.bin");
