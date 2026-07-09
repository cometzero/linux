// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora ltd. */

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

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>

#include "panthor_fw.h"
#include "panthor_fw_common.h"
#include "panthor_gem.h"
#include "panthor_gpu.h"
#include "panthor_hw.h"
#include "panthor_regs.h"
#include "panthor_sched.h"

/**
 * iface_fw_to_cpu_addr() - Turn an MCU address into a CPU address
 * @ptdev: Device.
 * @mcu_va: MCU address.
 *
 * Return: NULL if the address is not part of the shared section, non-NULL otherwise.
 */
void *iface_fw_to_cpu_addr(struct panthor_device *ptdev, u32 mcu_va)
{
	u64 shared_mem_start = panthor_kernel_bo_gpuva(ptdev->fw->shared_section->mem);
	u64 shared_mem_end = shared_mem_start +
			     panthor_kernel_bo_size(ptdev->fw->shared_section->mem);
	if (mcu_va < shared_mem_start || mcu_va >= shared_mem_end)
		return NULL;

	return ptdev->fw->shared_section->mem->kmap + (mcu_va - shared_mem_start);
}

/**
 * panthor_fw_wait_acks() - Wait for requests to be acknowledged by the FW.
 * @ptdev: Device.
 * @req_ptr: Pointer to the req register.
 * @ack_ptr: Pointer to the ack register.
 * @req_mask: Mask of requests to wait for.
 * @acked: Pointer to field that's updated with the acked requests.
 * If the function returns 0, *acked == req_mask.
 * @timeout_ms: Timeout expressed in milliseconds.
 * @csg_suspend_id_bm: 0 or Suspending CSG id bit mask.
 *
 * Return: 0 on success, -ETIMEDOUT otherwise.
 */
int panthor_fw_wait_acks(struct panthor_device *ptdev, const u32 *req_ptr,
				const u32 *ack_ptr, u32 req_mask, u32 *acked,
				u32 timeout_ms, u32 csg_suspend_id_bm)
{
	u32 ack, req = READ_ONCE(*req_ptr) & req_mask;
	wait_queue_head_t *wq =  &ptdev->fw->req_waitqueue;
	int ret;

	/* Busy wait for a few µsecs before falling back to a sleeping wait. */
	*acked = req_mask;
	ret = read_poll_timeout_atomic(READ_ONCE, ack,
				       (ack & req_mask) == req,
				       0, 10, 0,
				       *ack_ptr);
	if (!ret)
		return 0;

	if (panthor_fw_is_hanging(ptdev))
		goto timeout_exit;

	if (wait_event_timeout(*wq, !csg_suspend_id_bm ?
			      ((READ_ONCE(*ack_ptr) & req_mask) == req) :
			       panthor_sched_check_csg_suspend_and_handle_cs_fault(ptdev,
										csg_suspend_id_bm),
			       msecs_to_jiffies(timeout_ms)))
		return 0;

	/* Check one last time, in case we were not woken up for some reason. */
	ack = READ_ONCE(*ack_ptr);
	if ((ack & req_mask) == req)
		return 0;

timeout_exit:
	*acked = ~(req ^ ack) & req_mask;
	return -ETIMEDOUT;
}

void *panthor_get_glb_iface_cpu_addr(struct panthor_device *ptdev,
					    u64 glb_iface_gpu_va,
					    u64 glb_iface_size)
{
	struct panthor_fw_section *section = NULL;
	int ret;

	section = panthor_get_fw_image_section(ptdev, glb_iface_gpu_va, glb_iface_size, false);
	if (drm_WARN_ON(&ptdev->base, !section))
		return NULL;

	if (section->flags & CSF_FW_BINARY_IFACE_ENTRY_DYNAMIC)
		return NULL;

	ret = panthor_kernel_bo_vmap(section->mem);
	if (ret) {
		drm_err(&ptdev->base, "panthor_kernel_bo_vmap failed: %d", ret);
		return NULL;
	}

	return section->mem->kmap + (glb_iface_gpu_va - panthor_kernel_bo_gpuva(section->mem));
}

const char *panthor_fw_mcu_status(struct panthor_device *ptdev)
{
	static const char * const status_str[] = {
		[MCU_STATUS_DISABLED] = "DISABLED",
		[MCU_STATUS_ENABLED] = "ENABLED",
		[MCU_STATUS_HALT] = "HALT",
		[MCU_STATUS_FATAL] = "FATAL",
	};
	u32 status;

	if (!panthor_has_gpu_access(ptdev))
		return "DISABLED (reset value)";

	status = gpu_read(ptdev, MCU_CTRL_REG(ptdev, MCU_STATUS));

	return (status < ARRAY_SIZE(status_str)) ? status_str[status] : "UNKNOWN";
}
