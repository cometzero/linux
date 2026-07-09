// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <drm/drm_drv.h>
#include <drm/drm_exec.h>
#include <drm/drm_managed.h>
#include <drm/drm_vma_manager.h>
#include <drm/gpu_scheduler.h>
#include <drm/panthor_drm.h>

#include <kunit/static_stub.h>

#include <linux/build_bug.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/iosys-map.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

#include "../panthor_xgs.h"
#include "../panthor_devfreq.h"
#include "../panthor_device.h"
#include "../panthor_fw.h"
#include "../panthor_fw_common.h"
#include "../panthor_gem.h"
#include "../panthor_gpu.h"
#include "../panthor_gpu_metrics.h"
#include "../panthor_heap.h"
#include "../panthor_hw.h"
#include "../panthor_mmu.h"
#include "../panthor_props.h"
#include "../panthor_pwr.h"
#include "../panthor_regs.h"
#include "../panthor_sched.h"
#include "../panthor_sched_common.h"
#include "../panthor_syncobj.h"
#include "../panthor_trace.h"

#include "panthor_fw.h"
#include "panthor_fw_iface.h"
#include "panthor_sched.h"


#define TICK_INTERVAL_MS                        20

#ifdef CONFIG_DRM_PANTHOR_CSG_START_TIMEOUT_MS
#define CSG_START_TIMEOUT_MS CONFIG_DRM_PANTHOR_CSG_START_TIMEOUT_MS
#else
#define CSG_START_TIMEOUT_MS                    400
#endif

#ifdef CONFIG_DRM_PANTHOR_CSG_RESUME_TIMEOUT_MS
#define CSG_RESUME_TIMEOUT_MS CONFIG_DRM_PANTHOR_CSG_RESUME_TIMEOUT_MS
#else
#define CSG_RESUME_TIMEOUT_MS                   400
#endif

#ifdef CONFIG_DRM_PANTHOR_CSG_SUSPEND_TIMEOUT_MS
#define CSG_SUSPEND_TIMEOUT_MS CONFIG_DRM_PANTHOR_CSG_SUSPEND_TIMEOUT_MS
#else
#define CSG_SUSPEND_TIMEOUT_MS                  2000
#endif

#ifdef CONFIG_DRM_PANTHOR_CSG_TERMINATE_TIMEOUT_MS
#define CSG_TERMINATE_TIMEOUT_MS CONFIG_DRM_PANTHOR_CSG_TERMINATE_TIMEOUT_MS
#else
#define CSG_TERMINATE_TIMEOUT_MS                400
#endif

#ifdef CONFIG_DRM_PANTHOR_GPU_ENTER_PROTM_TIMEOUT_US
#define GPU_ENTER_PROTM_TIMEOUT_US CONFIG_DRM_PANTHOR_GPU_ENTER_PROTM_TIMEOUT_US
#else
#define GPU_ENTER_PROTM_TIMEOUT_US		500000
#endif

#define DEFAULT_RECLAIM_TIMER_MIN_EMPTY_INTERVAL_MS (60 * 1000)

#define for_each_in_use_csg(csg_id, sched) \
	for_each_set_bit(csg_id, (sched)->csg_slot_inuse_mask, (sched)->csg_slot_count)

struct panthor_group_priv_data {
	/** @tiler_oom: Mask of queues that have a tiler OOM event to process. */
	u32 tiler_oom;
};

static bool group_is_empty(struct panthor_group *group);
static void group_process_tiler_oom(struct panthor_group *group, u32 cs_id,
				    bool skip_notify);
static void panthor_on_slot_group_destroy(struct panthor_group *group);
static bool check_group_status_after_gpu_suspend(struct panthor_group *group);
static void mark_group_unrecoverable(struct panthor_group *group);

static bool suspend_info_present(struct panthor_am_fw_csg_iface *csg_iface)
{
	return !!(csg_iface->output->gpu_suspend_info & CSG_GPU_SUSPEND_INFO_SUSPENDED_MASK);
}

static bool group_suspend_info_present(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_am_fw_csg_iface *csg_iface;

	lockdep_assert_held(&sched->lock);

	csg_iface = panthor_am_fw_get_csg_iface(group->ptdev, group->csg_id);
	if (drm_WARN_ON_ONCE(&ptdev->base, !csg_iface))
		return false;

	return suspend_info_present(csg_iface);
}

static bool panthor_sched_suspended(struct panthor_device *ptdev)
{
	return panthor_am_fw_gpu_suspended(ptdev);
}

static void panthor_sched_watchdog_resume(struct panthor_scheduler *sched)
{
	u64 now = get_jiffies_64();
	u32 csg_id;

	for_each_set_bit(csg_id, sched->csg_slot_pending_state_change_mask,
			 sched->csg_slot_count)
		sched->csg_slots[csg_id].req_start_time = now;
}

static void panthor_sched_watchdog_suspend(struct panthor_scheduler *sched)
{
	struct panthor_csg_slot *csg_slot;
	u64 now = get_jiffies_64();
	u32 csg_id;

	for_each_set_bit(csg_id, sched->csg_slot_pending_state_change_mask,
			 sched->csg_slot_count) {
		csg_slot = &sched->csg_slots[csg_id];

		/*
		 * Accumulate the time the scheduler is resumed into the
		 * @req_pending_time.
		 */
		csg_slot->req_pending_time += (now - csg_slot->req_start_time);
	}
}

static bool sched_has_csg_slot_pending_requests(struct panthor_scheduler *sched)
{
	return !bitmap_empty(sched->csg_slot_pending_state_change_mask, sched->csg_slot_count);
}

static bool csg_slot_has_pending_request(struct panthor_scheduler *sched, int csg_id)
{
	return test_bit(csg_id, sched->csg_slot_pending_state_change_mask);
}

static int csg_slot_pending_request_get(struct panthor_scheduler *sched, int csg_id)
{
	struct panthor_csg_slot *csg_slot;

	lockdep_assert_held(&sched->lock);

	if (drm_WARN_ON(&sched->ptdev->base, csg_id < 0 || csg_id >= MAX_CSGS))
		return -EINVAL;

	if (drm_WARN_ON(&sched->ptdev->base, csg_slot_has_pending_request(sched, csg_id)))
		return -EINVAL;

	csg_slot = &sched->csg_slots[csg_id];

	csg_slot->req_start_time = get_jiffies_64();
	csg_slot->req_pending_time = 0;
	set_bit(csg_id, sched->csg_slot_pending_state_change_mask);

	return 0;
}

static int csg_slot_pending_request_put(struct panthor_scheduler *sched, int csg_id)
{
	lockdep_assert_held(&sched->lock);

	if (drm_WARN_ON(&sched->ptdev->base, csg_id < 0 || csg_id >= MAX_CSGS))
		return -EINVAL;

	if (drm_WARN_ON(&sched->ptdev->base, !csg_slot_has_pending_request(sched, csg_id)))
		return -EINVAL;

	clear_bit(csg_id, sched->csg_slot_pending_state_change_mask);
	return 0;
}

/**
 * group_bind_locked() - Bind a group to a group slot
 * @group: Group.
 * @csg_id: Slot.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
group_bind_locked(struct panthor_group *group, u32 csg_id)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_csg_slot *csg_slot;
	int ret;
	int as_id = panthor_vm_as(group->vm);

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, group->csg_id != -1 || csg_id >= MAX_CSGS ||
			ptdev->scheduler->csg_slots[csg_id].group))
		return -EINVAL;

	ret = panthor_vm_alloc_id(group->vm);
	if (ret)
		return ret;

	ret = panthor_am_fw_map_csg_iface_mem(ptdev, group->csg_iface_mem, csg_id);
	if (ret)
		goto free_vm_id;

	ret = panthor_am_fw_map_suspend_buf_mem(ptdev, group->suspend_buf, csg_id, false);
	if (ret)
		goto unmap_csg_iface_mem;

	if (group->protm_suspend_buf) {
		ret = panthor_am_fw_map_suspend_buf_mem(ptdev, group->protm_suspend_buf,
							csg_id, true);
		if (ret)
			goto unmap_suspend_buf;
	}

	ret = panthor_am_fw_map_csg_user_io_mem(ptdev, group->user_io_mem, csg_id);
	if (ret)
		goto unmap_protm_suspend_buf;

	if (as_id < 0) {
		/**
		 * Map CTX_INPUT, CTX_PRIV and CSG_SET_PRIV memory as this is the first group
		 * bound for the VM.
		 */
		ret = panthor_fw_map_csg_ctx_mem(ptdev, group->vm);
		if (ret)
			goto unmap_csg_user_io_mem;
	}

	panthor_vm_add_group_to_list(group->vm, &group->vm_node);

	csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	group_get(group);
	group->csg_id = csg_id;
	set_bit(csg_id, ptdev->scheduler->csg_slot_inuse_mask);
	ptdev->scheduler->used_csg_slot_count++;

	/* Dummy doorbell allocation: doorbell is assigned to the group and
	 * all queues use the same doorbell.
	 *
	 * TODO: Implement LRU-based doorbell assignment, so the most often
	 * updated queues get their own doorbell, thus avoiding useless checks
	 * on queues belonging to the same group that are rarely updated.
	 */
	group->doorbell_id = (csg_id % 63) + 1;

	/* Unmap the dummy doorbell page (if mapped) */
	unmap_mapping_range(ptdev->base.anon_inode->i_mapping,
			    PANTHOR_DOORBELL_OFFSET(group->gid - 1), 0, 1);

	csg_slot->group = group;
	panthor_gpu_metrics_csg_assigned(ptdev, csg_id, group->aid);

	return 0;

unmap_csg_user_io_mem:
	panthor_am_fw_unmap_csg_user_io_mem(ptdev, group->user_io_mem, csg_id);
unmap_protm_suspend_buf:
	if (group->protm_suspend_buf)
		panthor_am_fw_unmap_suspend_buf_mem(ptdev, group->protm_suspend_buf, csg_id, true);
unmap_suspend_buf:
	panthor_am_fw_unmap_suspend_buf_mem(ptdev, group->suspend_buf, csg_id, false);
unmap_csg_iface_mem:
	panthor_am_fw_unmap_csg_iface_mem(ptdev, csg_id);
free_vm_id:
	panthor_vm_free_id(group->vm);

	return ret;
}

/**
 * group_unbind_locked_keep_slot() - Unbind a group from a slot but keep the slot in use.
 * @group: Group to unbind.
 */
static void
group_unbind_locked_keep_slot(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_csg_slot *slot;
	u32 csg_id = group->csg_id;
	int as_id = panthor_vm_as(group->vm);

	lockdep_assert_held(&ptdev->scheduler->lock);

	panthor_vm_remove_group_from_list(group->vm, &group->vm_node);
	slot = &ptdev->scheduler->csg_slots[csg_id];
	if (group->protm_suspend_buf)
		panthor_am_fw_unmap_suspend_buf_mem(ptdev, group->protm_suspend_buf, csg_id, true);
	panthor_am_fw_unmap_suspend_buf_mem(ptdev, group->suspend_buf, csg_id, false);
	panthor_am_fw_unmap_csg_user_io_mem(ptdev, group->user_io_mem, csg_id);
	panthor_vm_free_id(group->vm);
	/* Unmap CTX_INPUT & CTX_PRIV memory if this is the last bound group
	 * for the VM.
	 */
	if (panthor_vm_as(group->vm) < 0)
		panthor_fw_unmap_csg_ctx_mem(ptdev, group->vm, as_id);
	group->csg_id = -1;

	panthor_gpu_metrics_csg_unassigned(ptdev, csg_id);

	group->doorbell_id = -1;

	/* Unmap the dummy doorbell page (if mapped) */
	unmap_mapping_range(ptdev->base.anon_inode->i_mapping,
			    PANTHOR_DOORBELL_OFFSET(group->gid - 1), 0, 1);

	slot->group = NULL;
	group_put(group);
}

/**
 * group_unbind_locked() - Unbind a group from a slot and vacate the slot.
 * @group: Group to unbind.
 */
static void
group_unbind_locked(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	u32 csg_id = group->csg_id;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, csg_id < 0 || csg_id >= MAX_CSGS))
		return;

	group_unbind_locked_keep_slot(group);
	panthor_am_fw_unmap_csg_iface_mem(ptdev, csg_id);
	clear_bit(csg_id, ptdev->scheduler->csg_slot_inuse_mask);
	ptdev->scheduler->used_csg_slot_count--;
}

/**
 * cs_slot_prog_locked() - Program a queue slot
 * @ptdev: Device.
 * @csg_id: Group slot ID.
 * @cs_id: Queue slot ID.
 *
 * Program a queue slot with the queue information so things can start being
 * executed on this queue.
 *
 * The group slot must have a group bound to it already (group_bind_locked()).
 */
static int
cs_slot_prog_locked(struct panthor_device *ptdev, u32 csg_id, u32 cs_id)
{
	struct panthor_group * const group = ptdev->scheduler->csg_slots[csg_id].group;
	struct panthor_group_priv_data *priv_data;
	struct panthor_queue *queue;
	struct panthor_am_fw_cs_input_iface *cs_iface_input;
	struct panthor_am_fw_cs_output_iface *cs_iface_output;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON_ONCE(&ptdev->base, !group))
		return -EINVAL;

	if (drm_WARN_ON_ONCE(&ptdev->base, cs_id >= group->queue_count))
		return -EINVAL;

	priv_data = group->priv;
	queue = group->queues[cs_id];
	if (drm_WARN_ON_ONCE(&ptdev->base, !queue))
		return -EINVAL;

	cs_iface_input = panthor_am_fw_get_cs_iface_input(ptdev, csg_id, cs_id);
	cs_iface_output = panthor_am_fw_get_cs_iface_output(ptdev, csg_id, cs_id);

	queue->iface.input->extract = queue->iface.output->extract;
	drm_WARN_ON(&ptdev->base, queue->iface.input->insert < queue->iface.input->extract);

	cs_iface_input->ringbuf_base = panthor_kernel_bo_gpuva(queue->ringbuf);
	cs_iface_input->ringbuf_size = queue->ringbuf_size;
	cs_iface_input->ack_irq_mask = ~0;
	cs_iface_input->instr_config = CS_INSTR_CONFIG_EVENT_SIZE(queue->trace_event_size) |
		CS_INSTR_CONFIG_EVENT_STATE(queue->trace_event_state);
	cs_iface_input->instrbuf_size = queue->tracebuf ? queue->tracebuf->obj->size : 0;
	cs_iface_input->instrbuf_base = queue->tracebuf ? queue->tracebuf->va_node->start : 0;
	cs_iface_input->instrbuf_offset_ptr = queue->trace_buffer_offset_ptr;

	if (priv_data->tiler_oom & BIT(cs_id))
		group_process_tiler_oom(group, cs_id, true);
	else
		panthor_fw_update_cs_reqs(ptdev, cs_iface_input,
					  cs_iface_output->ack, CS_TILER_OOM);

	if (queue->iface.input->insert != queue->iface.input->extract && queue->timeout_suspended) {
		drm_sched_resume_timeout(&queue->scheduler, queue->remaining_time);
		queue->timeout_suspended = false;
	}

	return 0;
}

/**
 * cs_slot_sync_queue_state_locked() - Synchronize the queue slot priority
 * @ptdev: Device.
 * @csg_id: Group slot.
 * @cs_id: Queue slot.
 *
 * Queue state is updated on group suspend or STATUS_UPDATE event.
 */
static void cs_slot_sync_queue_state_locked(struct panthor_device *ptdev,
	u32 csg_id, u32 cs_id)
{
	struct panthor_group *group = ptdev->scheduler->csg_slots[csg_id].group;
	struct panthor_queue *queue = group->queues[cs_id];
	struct panthor_am_fw_cs_output_iface *cs_iface_output =
		panthor_am_fw_get_cs_iface_output(ptdev, csg_id, cs_id);
	u32 status_wait_cond;
	u64 syncwait_offset;
	bool syncwait_sync64;
	int ret;

	switch (cs_iface_output->status_blocked_reason) {
	case CS_STATUS_BLOCKED_REASON_UNBLOCKED:
		if (queue->iface.input->insert == queue->iface.output->extract &&
		    cs_iface_output->status_scoreboards == 0)
			group->idle_queues |= BIT(cs_id);
		break;

	case CS_STATUS_BLOCKED_REASON_SYNC_WAIT:
		syncwait_offset = cs_iface_output->status_wait_sync_offset;
		syncwait_sync64 = !!(cs_iface_output->status_wait & CS_STATUS_WAIT_SYNC_64B);
		if (queue->syncwait.syncobj &&
		    ((queue->syncwait.offset != syncwait_offset) ||
		     (queue->syncwait.sync64 != syncwait_sync64))) {
			panthor_syncobj_release(queue->syncwait.syncobj);
			queue->syncwait.syncobj = NULL;
		}
		queue->syncwait.offset = syncwait_offset;
		queue->syncwait.ref = cs_iface_output->status_wait_sync_value;
		status_wait_cond = cs_iface_output->status_wait & CS_STATUS_WAIT_SYNC_COND_MASK;
		queue->syncwait.gt = status_wait_cond == CS_STATUS_WAIT_SYNC_COND_GT;
		if (syncwait_sync64) {
			u64 sync_val_hi = cs_iface_output->status_wait_sync_value_hi;

			queue->syncwait.sync64 = true;
			queue->syncwait.ref |= sync_val_hi << 32;
		} else {
			queue->syncwait.sync64 = false;
		}

		ret = panthor_queue_eval_syncwait(group, cs_id);
		/* Check if sync wait is complete */
		if (ret == 1)
			return;

		if (ret < 0)
			drm_err_once(&ptdev->base,
				     "panthor_queue_eval_syncwait failed: %d", ret);
		if (list_empty(&group->wait_node)) {
			list_move_tail(&group->wait_node,
				&group->ptdev->scheduler->groups.waiting);
		}

		/* The queue is only blocked if there's no deferred operation
		 * pending, which can be checked through the scoreboard status.
		 */
		if (!cs_iface_output->status_scoreboards)
			group->blocked_queues |= BIT(cs_id);
		break;

	default:
		/* Other reasons are not blocking. Consider the queue as runnable
		 * in those cases.
		 */
		break;
	}
}

/**
 * csg_slot_sync_queues_state_locked() - Synchronize queue slot priorities of group
 * @ptdev: Device.
 * @csg_id: Group slot.
 *
 * Queue states are updated on group suspend or GPU suspend and sleep event.
 */
static void csg_slot_sync_queues_state_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_csg_slot *csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;
	u32 i;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON_ONCE(&ptdev->base, !group))
		return;

	group->idle_queues = 0;
	group->blocked_queues = 0;

	for (i = 0; i < group->queue_count; i++) {
		if (group->queues[i])
			cs_slot_sync_queue_state_locked(ptdev, csg_id, i);
	}
}

/**
 * csg_slot_set_endpoint_req() - Set value of CSG_EP_REQ register for a group.
 * @ptdev: Device.
 * @csg_id: Group slot.
 * @value: Value to store in register.
 */
static void csg_slot_set_endpoint_req(struct panthor_device *ptdev, u32 csg_id,
				      u64 value)
{
	struct panthor_am_fw_csg_iface *csg_iface;

	csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);
	csg_iface->input->endpoint_req = value;
}

static void update_csg_present_bit(struct panthor_device *ptdev, u32 csg_id, bool set_bit)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	u8 blk = csg_id >> 6;
	u8 within_blk = csg_id & 0x3f;

	if (set_bit)
		glb_iface->input->csg_present[blk] |= BIT_ULL(within_blk);
	else
		glb_iface->input->csg_present[blk] &= ~BIT_ULL(within_blk);
}

static int
csg_slot_prog_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_am_fw_csg_iface *csg_iface;
	struct panthor_csg_slot *csg_slot;
	struct panthor_group *group;
	u32 i;
	u64 endpoint_mask = 0;
	int ret;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, csg_id >= MAX_CSGS))
		return -EINVAL;

	csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	group = csg_slot->group;

	if (drm_WARN_ON(&ptdev->base, !group))
		return -EINVAL;

	if (drm_WARN_ON(&ptdev->base,
			((group->state != PANTHOR_CS_GROUP_CREATED) &&
			 (group->state != PANTHOR_CS_GROUP_SUSPENDED))))
		return -EINVAL;

	if (group->priority > MAX_CSG_PRIO)
		return -EINVAL;

	csg_iface = panthor_am_fw_get_csg_iface(group->ptdev, csg_id);
	if (drm_WARN_ON(&ptdev->base, !csg_iface))
		return -EINVAL;

#if !IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
	if ((group->state == PANTHOR_CS_GROUP_SUSPENDED) && !suspend_info_present(csg_iface)) {
		drm_warn(&ptdev->base,
			 "suspend_info unexpectedly not present on resume of group on csg %d",
			 group->csg_id);
		mark_group_unrecoverable(group);
		return -EINVAL;
	}
#endif
	if ((group->state == PANTHOR_CS_GROUP_CREATED) && suspend_info_present(csg_iface)) {
		drm_warn(&ptdev->base,
			 "suspend_info unexpectedly present on start of group on csg %d",
			 group->csg_id);
		mark_group_unrecoverable(group);
		return -EINVAL;
	}

	for (i = 0; i < group->queue_count; i++) {
		if (group->queues[i]) {
			ret = cs_slot_prog_locked(ptdev, csg_id, i);
			if (ret)
				return ret;
		}
	}

	csg_iface->input->allow_compute = U64_MAX;
	csg_iface->input->allow_fragment = U64_MAX;
	csg_iface->input->allow_other = U32_MAX;
	csg_iface->input->allow_neural = U64_MAX;
	endpoint_mask = CSG_EP_REQ_COMPUTE(group->max_compute_cores) |
			CSG_EP_REQ_FRAGMENT(group->max_fragment_cores) |
			CSG_EP_REQ_TILER(group->max_tiler_cores) |
			CSG_EP_REQ_NEURAL(group->max_neural_cores) |
			CSG_EP_REQ_COMP_PRI_THRESHOLD(group->comp_pri_threshold) |
			CSG_EP_REQ_COMP_PRI_RATIO(group->comp_pri_ratio);

	csg_slot_set_endpoint_req(ptdev, csg_id, endpoint_mask);

	csg_iface->input->config = CSG_CONFIG_NUM_CS(group->queue_count);
	csg_iface->input->config |= CSG_CONFIG_PRIORITY(group->priority);
	csg_iface->input->config |= CSG_CONFIG_CTX_ID(panthor_vm_as(group->vm));
	csg_iface->input->iter_trace_config = group->handle;
	csg_iface->input->ep_task_limit = CSG_EP_TASK_LIMIT_FRAGMENT_LIMIT(group->fragment_limit);
	csg_iface->input->dvs_buf = group->dvs_buf;
	csg_iface->input->ack_irq_mask = ~0;

	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req,
			       group->state == PANTHOR_CS_GROUP_SUSPENDED ?
					CSG_STATE_RESUME : CSG_STATE_START,
			       CSG_STATE_MASK);
	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req,
			       csg_iface->output->ack, CSG_LOAD_JASID);
	/* Due to the acquire & release of fw_cs_iface_lock twice, update to
	 * GLB_CSG_PRESENT[] array should get ordered with respect to the
	 * CSG_REQ.STATE bits automatically and hence no barrier is explicitly
	 * used here.
	 */
	update_csg_present_bit(ptdev, csg_id, true);

	panthor_am_fw_ring_csg_doorbells(ptdev, csg_id);

	group->state = (group->state == PANTHOR_CS_GROUP_SUSPENDED) ? PANTHOR_CS_GROUP_RESUMING :
								      PANTHOR_CS_GROUP_STARTING;
	TRACE_PANTHOR_GROUP_STATE(group);

	return csg_slot_pending_request_get(ptdev->scheduler, csg_id);
}

/**
 * cs_slot_set_fatal() - Set fatal state for queue slot.
 * @group: Queue to set fatal state for.
 * @cs_id: Queue slot to set fatal state for.
 */
static void cs_slot_set_fatal(struct panthor_group *group, u32 cs_id)
{
	panthor_group_set_fatal(group, BIT(cs_id));
	panthor_on_slot_group_destroy(group);
}

#define PANTHOR_DEFINE_AM_EVENT_INFO(__type, __msg, __event) \
	PANTHOR_DEFINE_EVENT_INFO(__type, panthor_am_fw_cs_output_iface, \
				  panthor_am_fw_get_cs_iface_output, __msg, __event)

PANTHOR_DEFINE_AM_EVENT_INFO(fault, "FAULT", DRM_PANTHOR_QUEUE_FAULT_EVENT);
PANTHOR_DEFINE_AM_EVENT_INFO(fatal, "FATAL", DRM_PANTHOR_QUEUE_FATAL_EVENT);

static void panthor_print_cs_fatal(struct drm_printer *printer, const void *data)
{
	u32 fatal = (u32)(uintptr_t)data;

	drm_printf(printer, "Reason: CS_FATAL, exception 0x%x\n", fatal);
}

/**
 * cs_slot_process_fatal_event_locked() - Process CS_FATAL event.
 * @ptdev: Device.
 * @csg_id: Group slot.
 * @cs_id: Queue slot.
 */
static void cs_slot_process_fatal_event_locked(struct panthor_device *ptdev,
				   u32 csg_id, u32 cs_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;
	struct panthor_queue *queue = group && cs_id < group->queue_count ?
				      group->queues[cs_id] : NULL;

	lockdep_assert_held(&sched->lock);

	const u32 fatal = panthor_queue_set_fatal_info(ptdev, group, queue, csg_id, cs_id);

	if (group)
		cs_slot_set_fatal(group, cs_id);

	if (CS_EXCEPTION_TYPE(fatal) == DRM_PANTHOR_EXCEPTION_CS_UNRECOVERABLE) {
		/* If this exception is unrecoverable, queue a reset, and make
		 * sure we stop scheduling groups until the reset has happened.
		 */
		struct panthor_reset_info reason;

		panthor_reset_info_init(&reason);
		reason.data = (void *)(uintptr_t)fatal;
		reason.print = panthor_print_cs_fatal;

		if (group) {
			reason.pid = group->task_info.pid;
			memcpy(&reason.task_comm, group->task_info.comm, sizeof(reason.task_comm));
		}

		panthor_device_schedule_reset_with_reason(ptdev, &reason);
		panthor_sched_cancel_tick_work(sched);
	} else {
		panthor_sched_queue_tick(sched, 0);
	}
}

/**
 * cs_slot_process_fault_event_locked() - Process CS_FAULT event.
 * @ptdev: Device.
 * @csg_id: Group slot.
 * @cs_id: Queue slot.
 */
static void cs_slot_process_fault_event_locked(struct panthor_device *ptdev,
				   u32 csg_id, u32 cs_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;
	struct panthor_queue *queue = group && cs_id < group->queue_count ?
				      group->queues[cs_id] : NULL;

	lockdep_assert_held(&sched->lock);

	const u32 fault = panthor_queue_set_fault_info(ptdev, group, queue, csg_id, cs_id);

	if (group)
		panthor_group_set_fault(group, BIT(cs_id));

	if (queue && CS_EXCEPTION_TYPE(fault) == DRM_PANTHOR_EXCEPTION_CS_INHERIT_FAULT) {
		u64 cs_extract = queue->iface.output->extract;
		struct panthor_job *job;

		spin_lock(&queue->fence_ctx.lock);
		list_for_each_entry(job, &queue->fence_ctx.in_flight_jobs, node) {
			if (cs_extract >= job->ringbuf.end)
				continue;

			if (cs_extract < job->ringbuf.start)
				break;

			dma_fence_set_error(job->done_fence, -EINVAL);
		}
		spin_unlock(&queue->fence_ctx.lock);
	}
}

static void panthor_report_tiler_oom_error(struct panthor_group *group, u32 cs_id)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_queue *queue = group->queues[cs_id];
	struct panthor_queue_event *event;

	lockdep_assert_held(&ptdev->scheduler->lock);

	event = panthor_queue_create_event(DRM_PANTHOR_QUEUE_FATAL_EVENT,
					   group->handle, cs_id, 0, 0, 0, 0, 0);
	if (!IS_ERR(event))
		list_add_tail(&event->link, &queue->events);
	else
		drm_err(&ptdev->base, "Failed to send tiler oom fatal event notification");

	cs_slot_set_fatal(group, cs_id);
}

static void group_process_tiler_oom(struct panthor_group *group, u32 cs_id,
				    bool skip_notify)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group_priv_data *priv_data = group->priv;
	struct panthor_queue *queue = group->queues[cs_id];
	struct panthor_heap_pool *heaps =
		panthor_vm_get_heap_pool(group->vm, false);
	struct panthor_am_fw_csg_iface *csg_iface =
		panthor_am_fw_get_csg_iface(ptdev, group->csg_id);
	struct panthor_am_fw_cs_input_iface *cs_iface_input =
		panthor_am_fw_get_cs_iface_input(ptdev, group->csg_id, cs_id);
	struct panthor_am_fw_cs_output_iface *cs_iface_output =
		panthor_am_fw_get_cs_iface_output(ptdev, group->csg_id, cs_id);
	u64 new_chunk_va = 0;
	int ret;

	lockdep_assert_held(&sched->lock);

	priv_data->tiler_oom &= ~BIT(cs_id);

	ret = panthor_heap_grow(heaps,
				queue->oom_data.heap_address,
				queue->oom_data.renderpasses_in_flight,
				queue->oom_data.pending_frag_count,
				&new_chunk_va);

	panthor_heap_pool_put(heaps);

	/* If the heap context doesn't have memory for us, we want to let the
	 * FW try to reclaim memory by waiting for fragment jobs to land or by
	 * executing the tiler OOM exception handler, which is supposed to
	 * implement incremental rendering.
	 */
	if (group->user_tiler_oom_handler_enabled &&
	    (queue->oom_data.pending_frag_count == 0) &&
	    (ret == -ENOMEM || ret == -EBUSY)) {
		drm_dbg(&ptdev->base,
			"Entering incremental rendering for CSG %d CSI %d",
			group->csg_id, cs_id);
	} else if (ret && ret != -EBUSY) {
		drm_warn(&ptdev->base, "Failed to extend the tiler heap");
		panthor_report_tiler_oom_error(group, cs_id);
		return;
	}

	cs_iface_input->heap_start = new_chunk_va;
	cs_iface_input->heap_end = new_chunk_va;
	panthor_fw_update_cs_reqs(ptdev, cs_iface_input, cs_iface_output->ack, CS_TILER_OOM);

	panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface, doorbell_req,
			       doorbell_ack, BIT(cs_id));

	if (!skip_notify)
		panthor_am_fw_ring_csg_doorbells(ptdev, group->csg_id);
}

/**
 * panthor_am_group_process_tiler_oom() - Process pending tiler OOM events.
 * @group: Group to process.
 */
void panthor_am_group_process_tiler_oom(struct panthor_group *group)
{
	struct panthor_group_priv_data *priv_data = group->priv;
	struct panthor_scheduler *sched = group->ptdev->scheduler;

	mutex_lock(&sched->lock);

	if (group->csg_id < 0)
		goto exit;

	while (priv_data->tiler_oom && group_can_run(group)) {
		u32 cs_id = ffs(priv_data->tiler_oom) - 1;

		group_process_tiler_oom(group, cs_id, panthor_sched_suspended(sched->ptdev));
	}

exit:
	mutex_unlock(&sched->lock);
}

static void
cs_slot_process_tiler_oom_event_locked(struct panthor_device *ptdev,
				       u32 csg_id, u32 cs_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;
	struct panthor_group_priv_data *priv_data;
	struct panthor_queue *queue;
	struct panthor_am_fw_cs_output_iface *cs_iface_output;
	u32 vt_start, vt_end, frag_end;

	lockdep_assert_held(&sched->lock);

	if (drm_WARN_ON(&ptdev->base, !group))
		return;

	if (drm_WARN_ON_ONCE(&ptdev->base, cs_id >= group->queue_count))
		return;

	priv_data = group->priv;
	queue = group->queues[cs_id];
	if (drm_WARN_ON_ONCE(&ptdev->base, !queue))
		return;

	if (!group_can_run(group))
		return;

	if (priv_data->tiler_oom & BIT(cs_id))
		return;

	cs_iface_output =
		panthor_am_fw_get_cs_iface_output(ptdev, csg_id, cs_id);
	vt_start = cs_iface_output->heap_vt_start;
	vt_end = cs_iface_output->heap_vt_end;
	frag_end = cs_iface_output->heap_frag_end;

	if (frag_end > vt_end || vt_end >= vt_start) {
		drm_warn(&ptdev->base,
			"Invalid Tiler Heap stats provided by FW: vt_start %d, vt_end %d, frag_end %d",
			vt_start, vt_end, frag_end);
		panthor_report_tiler_oom_error(group, cs_id);
		return;
	}

	queue->oom_data.heap_address = cs_iface_output->heap_address;
	queue->oom_data.renderpasses_in_flight = vt_start - frag_end;
	queue->oom_data.pending_frag_count = vt_end - frag_end;
	priv_data->tiler_oom |= BIT(cs_id);

	panthor_group_queue_tiler_oom_work(group);
}

static bool cs_slot_process_irq_locked(struct panthor_device *ptdev,
				       u32 csg_id, u32 cs_id)
{
	struct panthor_am_fw_cs_input_iface *cs_iface_input =
		panthor_am_fw_get_cs_iface_input(ptdev, csg_id, cs_id);
	struct panthor_am_fw_cs_output_iface *cs_iface_output =
		panthor_am_fw_get_cs_iface_output(ptdev, csg_id, cs_id);
	u32 req, ack, events;

	lockdep_assert_held(&ptdev->scheduler->lock);

	req = cs_iface_input->req;
	ack = cs_iface_output->ack;
	events = (req ^ ack) & CS_EVT_MASK;

	if (events & CS_FATAL)
		cs_slot_process_fatal_event_locked(ptdev, csg_id, cs_id);

	if (events & CS_FAULT)
		cs_slot_process_fault_event_locked(ptdev, csg_id, cs_id);

	if (events & CS_TILER_OOM)
		cs_slot_process_tiler_oom_event_locked(ptdev, csg_id, cs_id);

	/* We don't acknowledge the TILER_OOM event since its handling is
	 * deferred to a separate work.
	 */
	panthor_fw_update_cs_reqs(ptdev, cs_iface_input, ack, CS_FATAL | CS_FAULT);

	return (events & CS_FAULT) != 0;
}

static void
csg_slot_process_progress_timer_event_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;

	lockdep_assert_held(&sched->lock);

	group = csg_slot->group;
	if (!drm_WARN_ON(&ptdev->base, !group)) {
		drm_warn(&ptdev->base, "CSG_PROGRESS_TIMER_EVENT: pid=%d, comm=%s\n",
			 group->task_info.pid, group->task_info.comm);

		panthor_group_set_timedout(group);
		panthor_on_slot_group_destroy(group);
	}

	drm_warn(&ptdev->base, "CSG slot %d progress timeout\n", csg_id);

	panthor_sched_queue_tick(sched, 0);
}

static void csg_slot_process_load_jasid_event_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;
	struct panthor_am_fw_csg_iface *csg_iface =
			panthor_am_fw_get_csg_iface(ptdev, csg_id);

	lockdep_assert_held(&sched->lock);

	/* It is okay for the group pointer to be NULL here,
	 * LOAD_AS event would be ignored for a group for which TERMINATE request has been sent.
	 * If GPU is yielded before the TERMINATE request is handled then the group will be
	 * evicted straight away from the CSG slot but the slot will remain in use.
	 * Later on GPU resume, when FW sends the ACK for TERMINATE request, this function would
	 * be invoked again for the same CSG slot as the LOAD_AS event would still be in the
	 * pending state but the group pointer would have become NULL.
	 */
	if (!group)
		return;

	if (drm_WARN_ON(&ptdev->base, csg_iface->output->load_as_config == 0))
		return;

	if (drm_WARN_ON(&ptdev->base, csg_iface->output->load_as_config > sched->as_slot_count))
		return;

	if (!group_can_run(group))
		return;

	if (panthor_vm_active_with_jasid(group->vm, csg_iface->output->load_as_config, false))
		return;

	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface,
			req, csg_iface->output->ack, CSG_LOAD_JASID);
}

/* When a CSG receives a protm_prepare, setup the relevant allocations */
static void csg_slot_process_protm_prepare_event_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;
	struct panthor_am_fw_csg_iface *csg_iface =
			panthor_am_fw_get_csg_iface(ptdev, csg_id);
	int ret;

	lockdep_assert_held(&sched->lock);

	if (drm_WARN_ON(&ptdev->base, !group))
		return;

	if (!group_can_run(group))
		return;

	if (likely(!group->protm_suspend_buf)) {
		group->protm_suspend_buf = panthor_am_fw_alloc_protm_suspend_buf_mem(ptdev);
		if (IS_ERR_OR_NULL(group->protm_suspend_buf)) {
			group->protm_suspend_buf = NULL;
			drm_err(&ptdev->base, "Failed to alloc a protm suspend buffer");
			return;
		}

		ret = panthor_am_fw_map_suspend_buf_mem(ptdev, group->protm_suspend_buf,
							csg_id, true);
		if (ret) {
			panthor_kernel_bo_destroy(group->protm_suspend_buf);
			group->protm_suspend_buf = NULL;
			drm_err(&ptdev->base, "Failed to map protm suspend buffer");
			return;
		}
	} else {
		drm_warn(&ptdev->base, "Unexpected CSG_PROTM_PREPARE event for CSG %d", csg_id);
		panthor_device_schedule_reset(ptdev);
	}

	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req, csg_iface->output->ack,
			       CSG_PROTM_PREPARE);
}

static void invalidate_glb_user_output_mapping(struct panthor_file *pfile,
					       bool use_dummy_page)
{
	lockdep_assert_held(&pfile->ptdev->scheduler->lock);

	drm_WARN_ON(&pfile->ptdev->base,
		    use_dummy_page == pfile->groups->use_dummy_page_for_glb_user);

	pfile->groups->use_dummy_page_for_glb_user = use_dummy_page;

	drm_vma_node_unmap(&pfile->groups->glb_user_output_block_vma_node,
			   pfile->ptdev->base.anon_inode->i_mapping);
}

static void decrement_idle_off_slot_groups_cnt(struct panthor_group *group)
{
	lockdep_assert_held(&group->ptdev->scheduler->lock);

	drm_WARN_ON_ONCE(&group->ptdev->base,
			 group->state != PANTHOR_CS_GROUP_SUSPENDED);
	drm_WARN_ON_ONCE(&group->ptdev->base,
			 group->pfile->groups->idle_off_slot_groups <= 0);
	group->pfile->groups->idle_off_slot_groups--;
	if (!group->pfile->groups->idle_off_slot_groups)
		invalidate_glb_user_output_mapping(group->pfile, false);
}

static void cleanup_csg_iface_on_term_ack(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_am_fw_csg_iface *csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);

	lockdep_assert_held(&sched->lock);

	drm_WARN_ON_ONCE(&ptdev->base,
			 (csg_iface->input->req & CSG_STATE_MASK) != CSG_STATE_TERMINATE);

	csg_slot_pending_request_put(sched, csg_id);

	drm_WARN_ON_ONCE(&ptdev->base, !test_bit(csg_id, sched->csg_slot_term_pending_mask));
	clear_bit(csg_id, sched->csg_slot_term_pending_mask);

	drm_WARN_ON_ONCE(&ptdev->base, !test_bit(csg_id, sched->csg_slot_inuse_mask));
	clear_bit(csg_id, sched->csg_slot_inuse_mask);

	drm_WARN_ON_ONCE(&ptdev->base, !sched->used_csg_slot_count);
	sched->used_csg_slot_count--;

	panthor_am_fw_unmap_csg_iface_mem(ptdev, csg_id);
}

static void mark_group_suspended(struct panthor_group *group)
{
	KUNIT_STATIC_STUB_REDIRECT(mark_group_suspended, group);
	struct panthor_device *ptdev = group->ptdev;
	int csg_id = group->csg_id;

	lockdep_assert_held(&ptdev->scheduler->lock);

	guard(group_ref)(group);

	drm_WARN_ON(&ptdev->base, csg_id < 0);

	csg_slot_sync_queues_state_locked(ptdev, csg_id);
	if (!panthor_am_group_is_idle(group)) {
		list_move_tail(&group->run_node,
				&ptdev->scheduler->groups.runnable[group->priority]);
		ptdev->scheduler->groups.nr_runnable++;
	} else {
		list_move_tail(&group->run_node,
				&ptdev->scheduler->groups.idle[group->priority]);
		if (group->pfile->groups->idle_off_slot_groups++ == 0)
			invalidate_glb_user_output_mapping(group->pfile, true);
	}

	group_unbind_locked(group);
	group->state = PANTHOR_CS_GROUP_SUSPENDED;
	TRACE_PANTHOR_GROUP_STATE(group);
}

static void mark_group_terminated(struct panthor_group *group)
{
	KUNIT_STATIC_STUB_REDIRECT(mark_group_terminated, group);
	struct panthor_device *ptdev = group->ptdev;
	int csg_id = group->csg_id;

	lockdep_assert_held(&ptdev->scheduler->lock);

	guard(group_ref)(group);

	drm_WARN_ON(&ptdev->base, csg_id < 0);

	if (csg_id >= 0)
		group_unbind_locked(group);

	group->state = PANTHOR_CS_GROUP_TERMINATED;
	TRACE_PANTHOR_GROUP_STATE(group);

	panthor_group_term(group);
}

static void mark_group_unrecoverable(struct panthor_group *group)
{
	KUNIT_STATIC_STUB_REDIRECT(mark_group_unrecoverable, group);
	struct panthor_scheduler *sched = group->ptdev->scheduler;

	lockdep_assert_held(&sched->lock);

	mark_group_terminated(group);
	panthor_group_set_fatal(group, GENMASK(group->queue_count - 1, 0));
}

static void handle_start_resume_req_completion(struct panthor_group *group)
{
	group->state = PANTHOR_CS_GROUP_ACTIVE;
	TRACE_PANTHOR_GROUP_STATE(group);

	if (!group_can_run(group))
		panthor_on_slot_group_destroy(group);
}

static void handle_suspend_req_completion(struct panthor_group *group)
{
	struct panthor_scheduler *sched = group->ptdev->scheduler;

#if !IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
	if (unlikely(!group_suspend_info_present(group))) {
		drm_warn(&group->ptdev->base,
			 "suspend_info not present on suspend ACK for csg %d",
			 group->csg_id);
		mark_group_unrecoverable(group);
		panthor_device_schedule_reset(group->ptdev);
		return;
	}
#endif
	if (unlikely(!group_can_run(group)))
		mark_group_terminated(group);
	else
		mark_group_suspended(group);

	if (sched->groups.nr_runnable)
		panthor_sched_queue_tick(sched, 0);
}

static void handle_terminate_req_completion(struct panthor_group *group)
{
	struct panthor_scheduler *sched = group->ptdev->scheduler;

	mark_group_terminated(group);

	if (sched->groups.nr_runnable)
		panthor_sched_queue_tick(sched, 0);
}

static void handle_req_completion(struct panthor_device *ptdev, u32 csg_id, u32 req, u32 ack)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;

	lockdep_assert_held(&sched->lock);

	if (test_bit(csg_id, sched->csg_slot_term_pending_mask)) {
		if ((ack & CSG_STATE_MASK) == CSG_STATE_TERMINATE)
			cleanup_csg_iface_on_term_ack(ptdev, csg_id);
		return;
	}

	if (drm_WARN_ON(&ptdev->base, !group))
		return;

	if (drm_WARN(&ptdev->base, !csg_slot_has_pending_request(sched, csg_id),
		     "csg slot %d no longer has pending request group state = %u", csg_id,
		     group->state))
		return;

	if ((req & CSG_STATE_MASK) != (ack & CSG_STATE_MASK))
		return;

	csg_slot_pending_request_put(sched, csg_id);

	switch (req & CSG_STATE_MASK) {
	case CSG_STATE_START:
		drm_WARN_ON(&ptdev->base, group->state != PANTHOR_CS_GROUP_STARTING);
		handle_start_resume_req_completion(group);
		break;

	case CSG_STATE_RESUME:
		drm_WARN_ON(&ptdev->base, group->state != PANTHOR_CS_GROUP_RESUMING);
		handle_start_resume_req_completion(group);
		break;

	case CSG_STATE_SUSPEND:
		drm_WARN_ON(&ptdev->base, group->state != PANTHOR_CS_GROUP_SUSPENDING);
		handle_suspend_req_completion(group);
		break;

	case CSG_STATE_TERMINATE:
		drm_WARN_ON(&ptdev->base, group->state != PANTHOR_CS_GROUP_TERMINATING);
		handle_terminate_req_completion(group);
		break;
	}
}

static void sched_process_csg_irq_locked(struct panthor_device *ptdev, u32 csg_id)
{
	u32 req, ack, cs_irq_req, cs_irq_ack, cs_irqs, csg_events;
	u32 csg_evt_mask = CSG_EVT_MASK;
	struct panthor_am_fw_csg_iface *csg_iface;
	u32 ring_cs_db_mask = 0;
	bool reload_req_ack = false;
	bool ring_csg_db = false;

	trace_panthor_device_generic_work_guard(ptdev, "sched", "sched_process_csg_irq_locked");

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, csg_id >= ptdev->scheduler->csg_slot_count))
		return;

	csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);
	if (!csg_iface->obj)
		return;
	req = READ_ONCE(csg_iface->input->req);
	ack = READ_ONCE(csg_iface->output->ack);
	cs_irq_req = READ_ONCE(csg_iface->output->cs_irq_req);
	cs_irq_ack = READ_ONCE(csg_iface->input->cs_irq_ack);
	csg_events = (req ^ ack) & csg_evt_mask;

	/* There may not be any pending CSG/CS interrupts to process */
	if (req == ack && cs_irq_req == cs_irq_ack)
		goto out;

	/* Immediately set IRQ_ACK bits to be same as the IRQ_REQ bits before
	 * examining the CS_ACK & CS_REQ bits. This would ensure that Host
	 * doesn't miss an interrupt for the CS in the race scenario where
	 * whilst Host is servicing an interrupt for the CS, firmware sends
	 * another interrupt for that CS.
	 */
	csg_iface->input->cs_irq_ack = cs_irq_req;

	if (csg_events & CSG_LOAD_JASID) {
		csg_slot_process_load_jasid_event_locked(ptdev, csg_id);
		ring_csg_db = true;
	}

	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req, ack,
			       CSG_SYNC_UPDATE |
			       CSG_PROGRESS_TIMER_EVENT);

	if (csg_events & CSG_PROGRESS_TIMER_EVENT) {
		csg_slot_process_progress_timer_event_locked(ptdev, csg_id);
		reload_req_ack = true;
	}

	cs_irqs = cs_irq_req ^ cs_irq_ack;
	while (cs_irqs) {
		u32 cs_id = ffs(cs_irqs) - 1;

		if (cs_slot_process_irq_locked(ptdev, csg_id, cs_id))
			ring_cs_db_mask |= BIT(cs_id);

		cs_irqs &= ~BIT(cs_id);
		/* CSG termination could have been triggered on certain CS events,
		 * so reload CSG_REQ & ACK before checking for completion of
		 * pending requests.
		 */
		reload_req_ack = true;
	}

	if (csg_events & CSG_SYNC_UPDATE)
		csg_slot_sync_update_locked(ptdev, csg_id);

	if (reload_req_ack) {
		req = READ_ONCE(csg_iface->input->req);
		ack = READ_ONCE(csg_iface->output->ack);
	}

	if (csg_events & CSG_PROTM_PREPARE) {
		csg_slot_process_protm_prepare_event_locked(ptdev, csg_id);
		ring_csg_db = true;
	}

	if ((req & CSG_STATE_MASK) == CSG_STATE_TERMINATE)
		goto out;

	if (ring_cs_db_mask) {
		panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface, doorbell_req,
				    doorbell_ack, ring_cs_db_mask);
		ring_csg_db = true;
	}

	/* Notify FW only if needed */
	if (ring_csg_db)
		panthor_am_fw_ring_csg_doorbells(ptdev, csg_id);

out:
	if (csg_slot_has_pending_request(ptdev->scheduler, csg_id))
		handle_req_completion(ptdev, csg_id, req, ack);
}

static void sched_process_protm_exit_event_locked(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	lockdep_assert_held(&ptdev->scheduler->lock);

	/* Acknowledge the protm exit. */
	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface,
			req, glb_iface->output->ack, GLB_PROTM_EXIT);
	/* Ring the doorbell to make FW immediately notice the ACK for PROTM_EXIT and
	 * thereby also check if the re-entry to protected mode is required.
	 * Do not ring the doorbell if GPU has started SLEEP or already in SLEEP
	 * to avoid unnecessary wake up from SLEEP.
	 */
	if (!panthor_gpu_db_disabled(ptdev))
		gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	ptdev->scheduler->protected_mode = false;

	trace_panthor_mem_protm_exited(ptdev);
}

/**
 * panthor_am_sched_wait_enter_protm() - Poll for the entry of protected mode
 * @ptdev: Device.
 *
 * Checks for the following (success) conditions:
 *	1.) FW has entered protected mode
 *	2.) GPU subinstance needs to suspend, which overrides protected mode entry
 *	3.) FW decided not to enter protected mode and sent PROTM_EXIT signal before
 *	    the Host acknowledged the PROTM_ENTER
 *
 * On FW entering protected mode, ptdev->scheduler->protected_mode will be set to
 * true. This is the only success condition that results in this value being set.
 *
 * Return: 0 on success, or error code otherwise
 */
static int panthor_am_sched_wait_enter_protm(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u32 status;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (gpu_read_poll_timeout_atomic(ptdev, GPU_CTRL_REG(ptdev, GPU_STATUS), status,
					 (status & GPU_STATUS_PROTM_ACTIVE) ||
					 (GLB_STATE_GET(glb_iface->output->ack) ==
					  GLB_STATE_SUSPEND) ||
					 ((glb_iface->input->req ^ glb_iface->output->ack) &
					   GLB_PROTM_EXIT), 10, GPU_ENTER_PROTM_TIMEOUT_US)) {
		drm_err(&ptdev->base, "Wait for protected mode enter timed out");
		trace_panthor_mem_protm_enter_failed(ptdev);
		return -ETIMEDOUT;
	}

	/* Only set scheduler to protected mode if that's why
	 * gpu_read_poll_timeout_atomic() returned
	 */
	if (status & GPU_STATUS_PROTM_ACTIVE)
		ptdev->scheduler->protected_mode = true;

	trace_panthor_mem_protm_entered(ptdev);

	return 0;
}

static void sched_process_protm_enter_event_locked(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	lockdep_assert_held(&ptdev->scheduler->lock);

	/* If FW has signalled PROTM_ENTER then we cannot be in protected mode */
	ptdev->scheduler->protected_mode = false;

	trace_panthor_mem_protm_requested(ptdev);

	/* Do not let Host MMU operations run while Host is acknowledging
	 * the PROTM_ENTER notification (WA for HW issues)
	 */
	guard(rwsem_write)(&ptdev->protm.sync_lock);

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
			       glb_iface->output->ack, GLB_PROTM_ENTER);

	/* If protected mode work is pending then FW should not enter
	 * SLEEP so do not need to check panthor_gpu_db_disabled()
	 */
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	/* Wait for the GPU to actually enter protected mode, failure
	 * to enter protected mode will result in reset
	 */
	if (panthor_am_sched_wait_enter_protm(ptdev))
		panthor_device_schedule_reset(ptdev);
}

static void panthor_am_sched_process_protm_events(struct panthor_device *ptdev)
{
	KUNIT_STATIC_STUB_REDIRECT(panthor_am_sched_process_protm_events, ptdev);
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u32 evt;

	lockdep_assert_held(&ptdev->scheduler->lock);

	evt = READ_ONCE(glb_iface->input->req) ^ READ_ONCE(glb_iface->output->ack);
	if (evt & GLB_PROTM_ENTER)
		sched_process_protm_enter_event_locked(ptdev);

	evt = READ_ONCE(glb_iface->input->req) ^ READ_ONCE(glb_iface->output->ack);
	if (evt & GLB_PROTM_EXIT)
		sched_process_protm_exit_event_locked(ptdev);
}

/**
 * terminate_off_slot_group() - Terminate off-slot group.
 * @group: Off-slot group to terminate.
 */
static void terminate_off_slot_group(struct panthor_group *group)
{
	lockdep_assert_held(&group->ptdev->scheduler->lock);

	if (group->state == PANTHOR_CS_GROUP_TERMINATED)
		return;

	/* Remove from the run queues, so the scheduler can't pick the
	 * group on the next tick.
	 */
	if (!list_empty(&group->run_node) && !panthor_am_group_is_idle(group)) {
		group->ptdev->scheduler->groups.nr_runnable--;
		drm_WARN_ON_ONCE(&group->ptdev->base,
				 group->ptdev->scheduler->groups.nr_runnable < 0);
	} else if ((group->state == PANTHOR_CS_GROUP_SUSPENDED) && panthor_am_group_is_idle(group))
		decrement_idle_off_slot_groups_cnt(group);

	group->state = PANTHOR_CS_GROUP_TERMINATED;
	TRACE_PANTHOR_GROUP_STATE(group);

	panthor_group_term(group);
}

/**
 * panthor_am_sched_mark_grps_in_vm_timedout() - Timeout all groups in this VM.
 * @vm: VM whose groups should be marked timed out.
 *
 * Walk the active CSG slots to find group pools that currently have work on the
 * GPU, then mark every registered group in those pools that belongs to @vm as
 * timed out. This includes both on-slot groups and off-slot groups waiting to be
 * scheduled.
 */
void panthor_am_sched_mark_grps_in_vm_timedout(struct panthor_vm *vm)
{
	struct panthor_device *ptdev = panthor_vm_device(vm);
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 csg_id;

	if (!sched)
		return;

	mutex_lock(&sched->lock);

	for_each_in_use_csg(csg_id, sched) {
		struct panthor_group *group = sched->csg_slots[csg_id].group;
		struct panthor_group *iter_group;
		struct panthor_file *pfile;
		struct panthor_group_pool *gpool;
		unsigned long j;

		if (!group)
			continue;

		pfile = group->pfile;
		gpool = pfile->groups;
		if (!gpool)
			continue;

		xa_for_each_marked(&gpool->xa, j, iter_group, GROUP_REGISTERED) {
			if (iter_group->vm != vm || iter_group->timedout)
				continue;

			panthor_group_set_timedout(iter_group);

			if (iter_group->csg_id >= 0)
				panthor_on_slot_group_destroy(iter_group);
			else
				terminate_off_slot_group(iter_group);
		}
	}

	mutex_unlock(&sched->lock);
}

void panthor_am_sched_term_active_ctx_grps(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group;
	struct panthor_group *iter_group;
	struct panthor_file *pfile;
	struct panthor_group_pool *gpool;
	unsigned long j;
	u32 csg_id;

	lockdep_assert_held(&sched->lock);
	/* Terminate all groups belonging to the active contexts */
	for_each_in_use_csg(csg_id, sched) {
		group = sched->csg_slots[csg_id].group;
		if (!group)
			continue;

		pfile = group->pfile;
		gpool = pfile->groups;
		if (!gpool)
			continue;

		xa_for_each_marked(&gpool->xa, j, iter_group, GROUP_REGISTERED) {
			if (iter_group->fatal_queues == GENMASK(iter_group->queue_count - 1, 0))
				continue;
			if (iter_group->vm != group->vm)
				continue;

			panthor_group_set_fatal(iter_group,
						GENMASK(iter_group->queue_count - 1, 0));

			if (iter_group->csg_id < 0)
				terminate_off_slot_group(iter_group);
		}
	}
}

static void sched_process_glb_fatal_locked(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	const u32 fatal_status = glb_iface->output->fatal_status;
	const u64 fatal_info = glb_iface->output->fatal_info;
	const char *error_string = "";

	lockdep_assert_held(&sched->lock);

	if (!(drm_WARN(&ptdev->base, fatal_status >= GLB_FATAL_STATUS_VALUE_COUNT,
		"Invalid GLB_FATAL_STATUS (%u)", fatal_status)))
		error_string = glb_fatal_status_errors[fatal_status];

	/* Retrieve GLB_FATAL_INFO from GLB output */
	drm_warn(&ptdev->base, "GLB_FATAL_STATUS: %s", error_string);
	drm_warn(&ptdev->base, "GLB_FATAL_INFO: 0x%llx", fatal_info);

	panthor_device_schedule_reset(ptdev);
}

static bool panthor_all_groups_idle(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	/* Check if there are non-idle off-slot groups */
	if (sched->groups.nr_runnable)
		return false;

	return true;
}

static void delegate_power_domains_on_idle_event(struct panthor_device *ptdev)
{
	int ret;

	if (ptdev->pwr_control_delegated)
		return;

	ret = panthor_pwr_delegate_domains(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Failed to delegate power domains");
		return;
	}

	if (panthor_fw_gpu_is_in_sleep(ptdev)) {
		panthor_fw_wakeup_mcu_from_sleep(ptdev);
		trace_panthor_device_generic_state(ptdev, "GLB_IDLE",
			"Wake up MCU for delegation");
	}

	ret = panthor_am_fw_set_glb_pwroff_timer_for_delegation(ptdev);
	if (ret)
		return;

	ptdev->pwr_control_delegated = true;
}

static void retract_power_domains_on_idle_event(struct panthor_device *ptdev)
{
	int ret;

	if (!ptdev->pwr_control_delegated)
		return;

	if (panthor_fw_gpu_is_in_sleep(ptdev)) {
		panthor_fw_wakeup_mcu_from_sleep(ptdev);
		trace_panthor_device_generic_state(ptdev, "GLB_IDLE",
			"Wake up MCU for retraction");
	}

	ret = panthor_am_fw_set_glb_pwroff_timer_for_retraction(ptdev);
	if (ret)
		return;

	ret = panthor_pwr_retract_domains(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Failed to retract power domains");
		return;
	}

	/* TODO: Remove once MIDHARC-6241 is implemented,
	 * as MCU will be responsible for powering on domains
	 */
	panthor_pwr_all_domains_power_on(ptdev);

	ptdev->pwr_control_delegated = false;
}

static void handle_power_policy_change_on_idle_event(struct panthor_device *ptdev)
{
	lockdep_assert_held(&ptdev->scheduler->lock);

	if (!ptdev->base.dev->power.runtime_auto && !ptdev->always_on) {
		ptdev->always_on = true;
		trace_panthor_device_generic_state(ptdev, "power",
						   "always_on_enabled");

		retract_power_domains_on_idle_event(ptdev);
	} else if (ptdev->base.dev->power.runtime_auto && ptdev->always_on) {
		ptdev->always_on = false;

		panthor_pwr_restore_core_mask(ptdev);

		trace_panthor_device_generic_state(ptdev, "power",
						   "always_on_disabled");

		delegate_power_domains_on_idle_event(ptdev);
	}
}

/**
 * handle_yield_irq_on_mcu_sleep() - Wakeup GPU from SLEEP and handle YIELD.
 * @ptdev: Device.
 * @status: Pending YIELD interrupts.
 *
 * This is called by either yield handler or idle handler in case GPU is in SLEEP.
 * Wake up GPU from SLEEP. In case of YIELD_NOW, GPU instance will be suspended and
 * its access window will be closed. Panthor doesn't have to do anything so return early.
 * In case of YIELD_IDLE idle timer needs to be enabled so that MCU FW can handle it.
 */
static void handle_yield_irq_on_mcu_sleep(struct panthor_device *ptdev, u32 status)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	lockdep_assert_held(&sched->lock);

	/* For MCU FW to handle YIELD request wake up GPU out of SLEEP. */
	panthor_fw_wakeup_mcu_from_sleep(ptdev);

	if (status & GPU_IRQ_YIELD_NOW)
		return;

	/* In case of YIELD_IDLE pending
	 * idle timer must be reenabled for MCU FW to handle it.
	 * Once YIELD_IDLE is handled the idle timer will be disabled
	 * in suspend caused by the event of AW closing.
	 */
	panthor_fw_enable_idle_timer(ptdev);
}

/**
 * sched_process_gpu_idle_event_locked() - IDLE_EVENT handler
 * @ptdev: Device.
 *
 * This is the main function to handler IDLE_EVENT.
 * Once it's confirmed that MCU FW has completed the SLEEP
 * turn off L2 and enable DB_MIRROR for host to receive request on behalf of FW.
 * The completion of SLEEP can be confirmed by three conditions below.
 * - MCU_STATUS is HALT
 * - GLB_STATE is SLEEP
 * - Doorbell to MCU is disabled.
 *
 * IDLE_EVENT might race with YIELD/SUSPEND. Avoid racing as follows.
 *
 * To avoid racing with SUSPEND, GLB_STATE could be in SUSPEND even though
 * other condtions are same as SLEEP. Do not take the SoI path (turning off L2)
 * since GPU subinstance will be suspended.
 *
 * To avoid racing with YIELD, if MCU is already in SLEEP wake up MCU
 * so that MCU FW can handle the request.
 *
 * Lastly start autosuspend timer if no runnable off-slot group exists.
 */
static void sched_process_gpu_idle_event_locked(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u32 evt;

	lockdep_assert_held(&sched->lock);

	/* Acknowledge GLB_IDLE */
	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req,
			       glb_iface->output->ack, GLB_IDLE);

	if (!panthor_has_gpu_access(ptdev) || sched->suspended)
		return;

	/* DB notification is disabled only by the FW when it starts the SoI sequence.
	 * DB_MIRROR irq is disabled by default and is enabled only inside this function
	 * to allow wake up of MCU on a Doorbell ring.
	 * - If DB notification is disabled and DB_MIRROR irq is also disabled, then
	 *   power down of L2 cache and enabling of DB_MIRROR irq needs to be done.
	 *   Also need to check for pending YIELD event for which MCU wake up is required.
	 * - But if DB notification is disabled and DB_MIRROR irq is enabled, then
	 *   somehow there was a spurious/redundant GLB_IDLE event and no special
	 *   actions are required.
	 */
	if (panthor_gpu_db_disabled(ptdev) && !panthor_gpu_db_mirror_enabled(ptdev)) {
		u32 status;

		if (panthor_fw_wait_mcu_status_halted(ptdev)) {
			drm_err(&ptdev->base, "GLB_IDLE but MCU FW hasn't halted yet");
			return;
		}

		drm_WARN_ON_ONCE(&ptdev->base,
			!panthor_fw_gpu_is_in_sleep(ptdev) && panthor_has_gpu_access(ptdev));

		status = gpu_read(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_RAWSTAT));

		if (status & GPU_YIELD_INTERRUPTS_MASK) {
			handle_yield_irq_on_mcu_sleep(ptdev, status);
			trace_panthor_device_generic_state(ptdev, "GLB_IDLE",
				"YIELD is pending");
			return;
		}

		handle_power_policy_change_on_idle_event(ptdev);

		/* Skip L2 power off and return early if FW was brought out of
		 * SLEEP state as a result of power policy change.
		 * FW is expected to send another GLB_IDLE event after the wake up
		 * when there are no more pending requests.
		 */
		if (!panthor_fw_gpu_is_in_sleep(ptdev))
			return;

		/* MCU is now in SLEEP.
		 * DB_MIRROR should be enabled.
		 * Turn off L2.
		 */
		ptdev->hw->ops.l2_power_off(ptdev);
		panthor_gpu_enable_db_mirror_interrupt(ptdev);
		trace_panthor_device_generic_state(ptdev, "GLB_IDLE", "MCU in SLEEP");
	} else {
		handle_power_policy_change_on_idle_event(ptdev);
	}

	evt = READ_ONCE(glb_iface->input->req) ^ READ_ONCE(glb_iface->output->ack);
	if (unlikely(evt & GLB_PROTM_ENTER)) {
		trace_panthor_device_generic_state(ptdev, "GLB_IDLE",
						   "PROTM_ENTER pending. Skip autosuspend");
		return;
	}

	/* There're runnable off-slot groups with pending work.
	 * Do not start RPM autosuspend timer.
	 * MCU FW will wake up on DB rung by the scheduler tick
	 * when an idle group is evicted.
	 */
	if (!panthor_all_groups_idle(ptdev)) {
		trace_panthor_device_generic_state(ptdev, "GLB_IDLE",
						   "Groups not idle. Skip autoususpend");
		return;
	}

	if (!sched->pm.has_ref)
		return;

	panthor_devfreq_record_idle(ptdev);
	pm_runtime_mark_last_busy(ptdev->base.dev);
	pm_runtime_put_autosuspend(ptdev->base.dev);
	sched->pm.has_ref = false;
	trace_panthor_device_generic_state(ptdev, "GLB_IDLE", "Start autosuspend");
}

/**
 * panthor_am_sched_process_global_irq_locked()
 * @ptdev: Device.
 *
 * Process the scheduling part of a global IRQ
 */
void panthor_am_sched_process_global_irq_locked(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u32 req, ack, evts;

	lockdep_assert_held(&ptdev->scheduler->lock);

	req = READ_ONCE(glb_iface->input->req);
	ack = READ_ONCE(glb_iface->output->ack);
	evts = (req ^ ack) & GLB_EVT_MASK;

	panthor_am_sched_process_protm_events(ptdev);

	if (evts & GLB_IDLE)
		sched_process_gpu_idle_event_locked(ptdev);

	if (ack & GLB_FATAL) {
		drm_warn(&ptdev->base, "FATAL error occurred");
		panthor_fw_dump_trace_buffer(ptdev);
		sched_process_glb_fatal_locked(ptdev);
	}
}

/**
 * panthor_am_sched_process_csg_events() - Process CSG events.
 * @ptdev: Device.
 * @events: Bitmask of events to process.
 */
void panthor_am_sched_process_csg_events(struct panthor_device *ptdev, u32 events)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	lockdep_assert_held(&ptdev->scheduler->lock);

	do {
		u64 blk_irq_ack = READ_ONCE(glb_iface->input->csg_blk_irq_ack);
		u64 blk_irq_req = READ_ONCE(glb_iface->output->csg_blk_irq_req);
		unsigned long csg_blks = (blk_irq_ack ^ blk_irq_req);
		u32 blk;

		if (!csg_blks)
			break;

		panthor_fw_update_reqs64(ptdev->fw_glb_iface_lock, glb_iface,
					 csg_blk_irq_ack,
					 blk_irq_req,
					 csg_blks);
		for_each_set_bit(blk, &csg_blks, 64) {
			u64 csg_irq_ack = READ_ONCE(glb_iface->input->csg_irq_ack[blk]);
			u64 csg_irq_req = READ_ONCE(glb_iface->output->csg_irq_req[blk]);
			unsigned long csgs = (csg_irq_ack ^ csg_irq_req);
			u32 csg;

			panthor_fw_update_reqs64(ptdev->fw_glb_iface_lock, glb_iface,
						 csg_irq_ack[blk],
						 csg_irq_req,
						 csgs);
			for_each_set_bit(csg, &csgs, 64) {
				u32 csg_id = (blk << 6) + csg;

				sched_process_csg_irq_locked(ptdev, csg_id);
			}
		}

		wake_up_all(&ptdev->scheduler->sched_waitqueue);
	} while (1);
}


/**
 * panthor_am_sched_send_sample_sync_blk_cnt() - Send SAMPLE_SYNC_BLK_CNT command to the FW.
 * @vm_groups_list: List of groups to perform the sync block count sample for.
 */
void panthor_am_sched_send_sample_sync_blk_cnt(struct list_head *vm_groups_list)
{
	struct panthor_group *group;

	list_for_each_entry(group, vm_groups_list, vm_node) {
		struct panthor_device *ptdev = group->ptdev;
		struct panthor_am_fw_csg_iface *csg_iface;

		lockdep_assert_held(&ptdev->scheduler->lock);

		if (drm_WARN_ON_ONCE(&ptdev->base, group->csg_id < 0))
			continue;

		csg_iface = panthor_am_fw_get_csg_iface(ptdev, group->csg_id);
		panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface, req,
				ack, CSG_SAMPLE_SYNC_BLK_CNT);
		panthor_am_fw_update_glb_page_for_csg_db(ptdev, group->csg_id);
		break;
	}
}

static int panthor_user_io_pages_vm_mremap(struct vm_area_struct *vma)
{
	pr_debug("Unexpected call to mremap method for User IO pages mapping vma");
	return -EINVAL;
}

static int panthor_user_io_pages_vm_split(struct vm_area_struct *vma, unsigned long addr)
{
	pr_debug("Unexpected call to split method for User IO pages mapping vma");
	return -EINVAL;
}

static void panthor_user_io_pages_vm_open(struct vm_area_struct *vma)
{
	pr_debug("Unexpected call to the open method for User IO pages mapping vma");
	vma->vm_private_data = NULL;
}

static void panthor_user_io_pages_vm_close(struct vm_area_struct *vma)
{
	struct panthor_group *group = vma->vm_private_data;

	/* Release the reference taken when the mapping was created */
	group_put(group);
}

static vm_fault_t panthor_user_io_pages_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct file *filp = vma->vm_file;
	struct drm_file *drm_filp = filp->private_data;
	struct panthor_file *pfile = drm_filp->driver_priv;
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_group *group;
	struct drm_gem_object *obj;
	pgoff_t page_offset;
	struct page *page;
	vm_fault_t ret = VM_FAULT_SIGBUS;
	pgprot_t pgprot = vma->vm_page_prot;
	int cookie;

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return ret;

	group = vma->vm_private_data;
	if (!group || !group->user_io_mem || (vma_pages(vma) != 2))
		goto exit;

	obj = group->user_io_mem->obj;
	if (vma->vm_pgoff != drm_vma_node_start(&obj->vma_node))
		goto exit;

	page_offset = (vmf->address - vma->vm_start) >> PAGE_SHIFT;
	if (page_offset >= 2 ||
	    drm_WARN_ON_ONCE(&ptdev->base, !to_panthor_bo(obj)->backing.pages))
		goto exit;

	panthor_vm_disconnect_lock(group->vm);
	if (!panthor_vm_validate(group->vm)) {
		page = to_panthor_bo(obj)->backing.pages[page_offset];
		/* Use uncached CPU mapping only when GPU device is not coherent */
		if (!ptdev->coherent)
			pgprot = pgprot_writecombine(pgprot);
		ret = vmf_insert_pfn_prot(vma, vmf->address, page_to_pfn(page), pgprot);
	}
	panthor_vm_disconnect_unlock(group->vm);

exit:
	drm_dev_exit(cookie);
	return ret;
}

static const struct vm_operations_struct panthor_user_io_pages_vm_ops = {
	.open = panthor_user_io_pages_vm_open,
	.close = panthor_user_io_pages_vm_close,
	.fault = panthor_user_io_pages_vm_fault,
	.mremap = panthor_user_io_pages_vm_mremap,
	.may_split = panthor_user_io_pages_vm_split,
};

/**
 * panthor_am_sched_handle_user_io_pages_mapping()
 * @pfile: Panthor file.
 * @vma: Memory area to update for User IO the page mapping.
 *
 * Handle the initial setup of User IO page mapping data,
 * before the pages are actually mapped.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_am_sched_handle_user_io_pages_mapping(struct panthor_file *pfile,
					       struct vm_area_struct *vma)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_group *group;
	u32 gid;
	int ret;

	if ((vma_pages(vma) != 2) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;

	gid =
		PANTHOR_USER_IO_GROUP_FROM_OFFSET(((u64)vma->vm_pgoff << PAGE_SHIFT)) + 1;
	group = group_from_id(gpool, gid);
	if (!group)
		return -EINVAL;

	if (!group->user_io_mem) {
		ret = -EINVAL;
		goto err_put_group;
	}

	/* Update the file offset to the actual globally unique value
	 * associated with the buffer object created for User IO mapping.
	 */
	vma->vm_pgoff = drm_vma_node_start(&group->user_io_mem->obj->vma_node);
	/* Store the group pointer for later access in page fault handler.
	 * Reference on the group has already been taken, which will be dropped
	 * when the mapping is closed.
	 */
	vma->vm_private_data = group;
	/* Install the custom vm ops */
	vma->vm_ops = &panthor_user_io_pages_vm_ops;
	/* Defer actual mapping to the fault handler. */
	vm_flags_set(vma,
		     VM_DONTCOPY | VM_DONTEXPAND |
		     VM_NORESERVE | VM_DONTDUMP | VM_PFNMAP);
	return 0;

err_put_group:
	group_put(group);
	return ret;
}

static bool can_disconnect_group(struct panthor_group *group, u64 min_empty_time)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_am_fw_csg_iface *csg_iface;
	u64 empty_ts, cur_ts;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, group->csg_id < 0))
		return false;

	csg_iface = panthor_am_fw_get_csg_iface(ptdev, group->csg_id);
	empty_ts = READ_ONCE(csg_iface->output->empty_status);

	if (!empty_ts)
		return false;

	if (!ptdev->scheduler->suspended)
		cur_ts = panthor_gpu_read_timestamp(ptdev);
	else {
		u64 diff_ns = ktime_get_raw_ns() - ptdev->scheduler->suspended_time_ns;
		u32 timer_rate = 0;

#ifdef CONFIG_ARM_ARCH_TIMER
		timer_rate = arch_timer_get_cntfrq();
#endif

		cur_ts = DIV_ROUND_UP_ULL(diff_ns * timer_rate, 1000000000ull) +
			 ptdev->scheduler->suspended_ts;
	}

	empty_ts <<= EMPTY_CFG_TS_SCALE_LOG2;

	if (cur_ts >= empty_ts)
		return (min_empty_time <= (cur_ts - empty_ts));

	return (min_empty_time <= (U64_MAX - empty_ts + cur_ts));
}

static bool disconnect_empty_group(struct panthor_group *group, u64 min_empty_time)
{
	struct panthor_device *ptdev = group->ptdev;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (!can_disconnect_group(group, min_empty_time))
		return false;

	unmap_mapping_range(ptdev->base.anon_inode->i_mapping,
		drm_vma_node_offset_addr(&group->user_io_mem->obj->vma_node),
		PAGE_SIZE, 1);

	for (u32 i = 0; i < group->queue_count; i++) {
		struct panthor_queue *queue = group->queues[i];

		if (!queue)
			continue;
		if (queue->iface.input->insert != queue->iface.output->extract)
			return false;
	}

	if (!group_is_empty(group))
		return false;

	return true;
}

/**
 * panthor_am_sched_disconnect_empty_vm_groups()
 * @vm_groups_list: List of VM groups to disconnect.
 * @min_empty_time: Minimum time required for a group to be empty.
 *
 * Disconnect empty groups from VM list.
 *
 * Return: true of the list was disconnected, false otherwise.
 */
bool panthor_am_sched_disconnect_empty_vm_groups(struct list_head *vm_groups_list,
					      u64 min_empty_time)
{
	struct panthor_group *group;

	list_for_each_entry(group, vm_groups_list, vm_node) {
		if (!disconnect_empty_group(group, min_empty_time))
			return false;
	}

	return true;
}

/**
 * panthor_am_sched_is_vm_groups_empty() - Check if the list of VM groups is empty.
 * @vm_groups_list: List of VM groups to check.
 *
 * Return: true if the list is empty, false otherwise.
 */
bool panthor_am_sched_is_vm_groups_empty(struct list_head *vm_groups_list)
{
	struct panthor_group *group;

	list_for_each_entry(group, vm_groups_list, vm_node) {
		if ((group->csg_id >= 0) && !group_is_empty(group))
			return false;
	}

	return true;
}

unsigned long
panthor_am_sched_empty_csgs_reclaim_pages_count(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	if (unlikely(!sched))
		return 0;

	scoped_guard(mutex_try, &sched->lock) {
		struct panthor_am_fw_global_iface *glb_iface =
			panthor_am_fw_get_glb_iface(ptdev);

		if (GLB_EMPTY_CSGS_FLAG_GET(glb_iface->output->csg_status) ||
		    !sched->used_csg_slot_count)
			return panthor_vm_reclaim_pages_count(ptdev);
	}

	return 0;
}

unsigned long
panthor_am_sched_empty_csgs_reclaim_priv_bos(struct panthor_device *ptdev,
					     unsigned int nr_to_scan,
					     unsigned long *remaining)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	if (unlikely(!sched))
		return 0;

	scoped_guard(mutex_try, &sched->lock) {
		struct panthor_am_fw_global_iface *glb_iface =
			panthor_am_fw_get_glb_iface(ptdev);

		if (GLB_EMPTY_CSGS_FLAG_GET(glb_iface->output->csg_status) ||
		    !sched->used_csg_slot_count)
			return panthor_vm_reclaim_priv_bos(ptdev, nr_to_scan, remaining, 0);
	}

	return 0;
}

static void csg_reclaim_work(struct work_struct *work)
{
	struct panthor_scheduler *sched = container_of(work, struct panthor_scheduler,
						       csg_reclaim_work.work);
	struct panthor_device *ptdev = sched->ptdev;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u32 timer_rate = 0;
	int cookie;

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return;

#ifdef CONFIG_ARM_ARCH_TIMER
	timer_rate = arch_timer_get_cntfrq();
#endif

	if (!timer_rate)
		return;

	mutex_lock(&sched->lock);
	if (GLB_EMPTY_CSGS_FLAG_GET(glb_iface->output->csg_status)) {
		u64 reclaim_timer_min_empty =
			((u64)sched->reclaim_timer_min_empty_ms * timer_rate) / 1000;
		unsigned long remaining = 0;

		panthor_vm_reclaim_priv_bos(ptdev, U64_MAX, &remaining, reclaim_timer_min_empty);
	}
	if (sched->pm.has_ref) {
		sched_queue_delayed_work(sched, csg_reclaim,
			msecs_to_jiffies(sched->reclaim_timer_min_empty_ms));
	}
	mutex_unlock(&sched->lock);

	drm_dev_exit(cookie);
}

static ssize_t
reclaim_timer_min_empty_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);

	if (!ptdev)
		return -EINVAL;

	return sysfs_emit(buf, "%u\n", ptdev->scheduler->reclaim_timer_min_empty_ms);
}

static ssize_t
reclaim_timer_min_empty_store(struct device *dev, struct device_attribute *attr,
			      const char *buff, size_t count)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	struct panthor_scheduler *sched;
	u32 reclaim_timer_min_empty_ms;
	int ret;

	if (!ptdev)
		return -EINVAL;

	sched = ptdev->scheduler;

	ret = kstrtou32(buff, 0, &reclaim_timer_min_empty_ms);
	if (ret)
		return ret;

	drm_dbg(&ptdev->base, "reclaim_timer_min_empty_ms: %u", reclaim_timer_min_empty_ms);

	mutex_lock(&sched->lock);
	sched->reclaim_timer_min_empty_ms = reclaim_timer_min_empty_ms;
	sched_queue_delayed_work(sched, csg_reclaim,
				 msecs_to_jiffies(reclaim_timer_min_empty_ms));
	mutex_unlock(&sched->lock);

	return count;
}

static DEVICE_ATTR_RW(reclaim_timer_min_empty);

static void csg_reclaim_sysfs_fini(void *arg)
{
	struct panthor_device *ptdev = arg;

	sysfs_remove_file(&ptdev->base.dev->kobj, &dev_attr_reclaim_timer_min_empty.attr);
}

static int csg_reclaim_work_init(struct panthor_device *ptdev, struct panthor_scheduler *sched)
{
	struct device *dev = ptdev->base.dev;
	int ret;

	INIT_DELAYED_WORK(&sched->csg_reclaim_work, csg_reclaim_work);
	sched->reclaim_timer_min_empty_ms = DEFAULT_RECLAIM_TIMER_MIN_EMPTY_INTERVAL_MS;

	if (!IS_ENABLED(CONFIG_ARM_ARCH_TIMER))
		return 0;

	ret = sysfs_create_file(&dev->kobj, &dev_attr_reclaim_timer_min_empty.attr);
	if (ret)
		return ret;

	return devm_add_action_or_reset(dev, csg_reclaim_sysfs_fini, ptdev);
}

static bool group_is_empty(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_am_fw_csg_iface *csg_iface;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&group->ptdev->base, group->csg_id < 0))
		return false;

	csg_iface = panthor_am_fw_get_csg_iface(ptdev, group->csg_id);
	if (csg_iface->output->empty_status)
		return true;

	return false;
}

/**
 * panthor_am_group_is_idle() - Check if group is idle.
 * @group: Group to check for idle.
 *
 * Return: true if group is idle, false otherwise.
 */
bool panthor_am_group_is_idle(struct panthor_group *group)
{
	u32 inactive_queues = group->idle_queues | group->blocked_queues;

	return hweight32(inactive_queues) == group->queue_count;
}

static int panthor_start_group(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 num_csgs = sched->csg_slot_count;
	u32 priority = group->priority;
	u32 csg_id;
	int ret;

	lockdep_assert_held(&sched->lock);
	csg_id = find_first_zero_bit(sched->csg_slot_inuse_mask, num_csgs);

	if (drm_WARN_ON(&ptdev->base, csg_id == num_csgs))
		return -ENOMEM;

	if (drm_WARN_ON(&ptdev->base, sched->csg_slots[csg_id].group))
		return -EINVAL;

	if (drm_WARN_ON_ONCE(&ptdev->base, priority >= PANTHOR_CSG_PRIORITY_COUNT))
		return -EINVAL;

	ret = group_bind_locked(group, csg_id);
	if (ret)
		return ret;

	list_move_tail(&group->run_node, &sched->groups.running[priority]);
	sched->groups.nr_runnable--;
	drm_WARN_ON_ONCE(&ptdev->base, sched->groups.nr_runnable < 0);

	ret = csg_slot_prog_locked(ptdev, csg_id);
	drm_WARN(&ptdev->base, ret, "Failed to program group to slot %u (%d)", csg_id, ret);
	/*
	 * csg_slot_prog_locked() can fail before issuing the START/RESUME request.
	 * Revert the off-slot runnable state if possible.
	 */
	if (ret && group->csg_id == csg_id && !csg_slot_has_pending_request(sched, csg_id)) {
		list_move_tail(&group->run_node, &sched->groups.runnable[priority]);
		sched->groups.nr_runnable++;
		group_unbind_locked(group);
	}

	return ret;
}

static int panthor_stop_group(struct panthor_group *group, bool term)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 csg_id = group->csg_id;
	struct panthor_am_fw_csg_iface *csg_iface =
			panthor_am_fw_get_csg_iface(ptdev, csg_id);

	lockdep_assert_held(&sched->lock);
	drm_WARN_ON(&ptdev->base, !term && !group_can_run(group));

	if (drm_WARN_ON(&ptdev->base, csg_slot_has_pending_request(sched, csg_id)))
		return -EINVAL;

	update_csg_present_bit(ptdev, csg_id, false);
	/* No barrier is explicitly used here between the update to GLB_CSG_PRESENT[]
	 * array and CSG_REQ.STATE bits. FW should still be able to see the update to
	 * GLB_CSG_PRESENT[] array by the time it receives a CSG doorbell that
	 * unexpectedly arrives after the completion of suspend/terminate request.
	 */
	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req,
			term ? CSG_STATE_TERMINATE : CSG_STATE_SUSPEND,
			CSG_STATE_MASK);

	panthor_am_fw_ring_csg_doorbells(ptdev, csg_id);

	group->state = term ? PANTHOR_CS_GROUP_TERMINATING : PANTHOR_CS_GROUP_SUSPENDING;
	TRACE_PANTHOR_GROUP_STATE(group);

	return csg_slot_pending_request_get(sched, csg_id);
}

static void handle_on_slot_group_destroy_after_suspend(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_am_fw_csg_iface *csg_iface =
		panthor_am_fw_get_csg_iface(ptdev, group->csg_id);

	trace_panthor_device_generic_work_guard(ptdev, "sched",
						"handle_on_slot_group_destroy_after_suspend");

	lockdep_assert_held(&sched->lock);

	guard(group_ref)(group);
	drm_WARN_ON(&ptdev->base, !panthor_sched_suspended(ptdev));

	if (unlikely(csg_slot_has_pending_request(sched, group->csg_id)))
		csg_slot_pending_request_put(sched, group->csg_id);

	update_csg_present_bit(ptdev, group->csg_id, false);
	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req, CSG_STATE_TERMINATE,
			       CSG_STATE_MASK);
	panthor_am_fw_update_glb_page_for_csg_db(ptdev, group->csg_id);

	set_bit(group->csg_id, sched->csg_slot_term_pending_mask);
	csg_slot_pending_request_get(sched, group->csg_id);

	group_unbind_locked_keep_slot(group);

	group->state = PANTHOR_CS_GROUP_TERMINATED;
	TRACE_PANTHOR_GROUP_STATE(group);

	panthor_group_term(group);
}

void panthor_am_sched_handle_db_mirror_irq(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	guard(mutex)(&sched->lock);

	/* Suspend request might have raced and put MCU in SUSPEND.
	 * Early return to avoid the racing.
	 */
	if (panthor_am_fw_gpu_suspended(ptdev)) {
		trace_panthor_device_generic_state(ptdev, "sched",
			"DB_MIRROR handler return early. MCU FW suspended");
		return;
	}

	panthor_fw_wakeup_mcu_from_sleep(ptdev);
	panthor_sched_immediate_tick(ptdev);
}

void panthor_am_sched_handle_yield_irq(struct panthor_device *ptdev, u32 status)
{
	/* There's nothing to do for YIELD irq before panthor initializes scheduler */
	if (unlikely(!ptdev->scheduler))
		return;

	guard(mutex)(&ptdev->scheduler->lock);

	if (!panthor_has_gpu_access(ptdev))
		return;

	if (panthor_gpu_db_disabled(ptdev)) {
		if (panthor_fw_wait_mcu_status_halted(ptdev)) {
			drm_err(&ptdev->base, "YIELD with DB disabled but MCU hasn't halted");
			return;
		}

		/* MCU is halted with DB disabled but GPU is not in SLEEP.
		 * This is unexpected state.
		 */
		if (drm_WARN_ON_ONCE(&ptdev->base, !panthor_fw_gpu_is_in_sleep(ptdev)))
			return;

		trace_panthor_device_generic_state(ptdev, "sched",
			"Yield requested while GPU is sleeping");

		handle_yield_irq_on_mcu_sleep(ptdev, status);

	} else {
		trace_panthor_device_generic_state(ptdev, "sched",
			"Yield requested while GPU is active");
	}
}

static struct panthor_group *get_idle_group_to_evict(struct panthor_scheduler *sched)
{
	struct panthor_device *ptdev = sched->ptdev;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_group *group;
	int prio;

	if (!GLB_EMPTY_CSGS_FLAG_GET(glb_iface->output->csg_status))
		return NULL;

	for (prio = PANTHOR_CSG_PRIORITY_LOW; prio < PANTHOR_CSG_PRIORITY_COUNT; prio++) {
		list_for_each_entry(group, &sched->groups.running[prio], run_node) {
			if (drm_WARN_ON_ONCE(&ptdev->base, group->csg_id < 0))
				continue;
			if (csg_slot_has_pending_request(sched, group->csg_id))
				continue;
			if (group_is_empty(group))
				return group;
		}
	}

	return NULL;
}

struct csg_state_change_timeout {
	const char *name;
	const unsigned int timeout_ms;
};

static const struct csg_state_change_timeout csg_state_change_timeouts[] = {
	[CSG_STATE_START] = { "START", CSG_START_TIMEOUT_MS },
	[CSG_STATE_RESUME] = { "RESUME", CSG_RESUME_TIMEOUT_MS },
	[CSG_STATE_SUSPEND] = { "SUSPEND", CSG_SUSPEND_TIMEOUT_MS },
	[CSG_STATE_TERMINATE] = { "TERMINATE", CSG_TERMINATE_TIMEOUT_MS },
};

static int check_pending_state_change_requests(struct panthor_scheduler *sched)
{
	struct panthor_device *ptdev = sched->ptdev;
	u64 now = get_jiffies_64();
	u32 csg_id;
	int ret = 0;

	lockdep_assert_held(&sched->lock);

	if (!sched_has_csg_slot_pending_requests(sched))
		return 0;

	/* This is a temporary WA to avoid false positives due to delayed
	 * wake up of MCU to service the doorbells. Sometimes the delay between
	 * MCU going to sleep and wake up of MCU can be more than the timeout
	 * value of CSG requests.
	 * DB_MIRROR irq is enabled to detect the doorbell rings after MCU has
	 * gone to sleep. The DB_MIRROR irq is enabled in the gpu idle work item
	 * and the irq is handled in the thread context and scheduler lock (mutex)
	 * is taken for that.
	 * The WA shall be removed once the wake up latency of MCU is reduced.
	 */
	if (panthor_gpu_db_disabled(ptdev))
		return 0;

	for_each_set_bit(csg_id, sched->csg_slot_pending_state_change_mask, sched->csg_slot_count) {
		struct panthor_am_fw_csg_iface *csg_iface;
		struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
		const struct csg_state_change_timeout *state_timeout;
		unsigned int pending_time;
		u32 req, ack;

		/* Skip the check if AW is closed to avoid false positives.
		 * FW may not have handled the requests because of the yield
		 * and the time gap between AW close and invocation of device
		 * suspend path can sometimes be larger than the timeout value.
		 */
		if (!panthor_has_gpu_access(ptdev))
			break;

		csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);
		if (drm_WARN_ON(&ptdev->base, !csg_iface))
			continue;

		req = READ_ONCE(csg_iface->input->req);
		ack = READ_ONCE(csg_iface->output->ack);

		trace_panthor_sched_csg_pending_req(ptdev, csg_id, req, ack);
		if ((req & CSG_STATE_MASK) == (ack & CSG_STATE_MASK)) {
			handle_req_completion(ptdev, csg_id, req, ack);
			continue;
		}

		pending_time = jiffies_to_msecs(csg_slot->req_pending_time +
						(now - csg_slot->req_start_time));
		state_timeout = &csg_state_change_timeouts[req & CSG_STATE_MASK];

		if (pending_time >= state_timeout->timeout_ms) {
			drm_warn(&ptdev->base, "CSG %d %s request timed out", csg_id,
				 state_timeout->name);
			struct panthor_group *group = csg_slot->group;

			if (group)
				panthor_group_set_timedout(group);
			else
				drm_warn(&ptdev->base,
					 "CSG %d timed out with no group assigned", csg_id);
			ret = -ETIMEDOUT;
		}
	}

	if (ret)
		return ret;

	if (sched_has_csg_slot_pending_requests(sched))
		panthor_sched_queue_tick(sched, msecs_to_jiffies(TICK_INTERVAL_MS));

	return 0;
}

static int handle_tick(struct panthor_scheduler *sched)
{
	struct panthor_device *ptdev = sched->ptdev;
	struct panthor_group *group, *group_tmp;
	int ret = 0;

	trace_panthor_device_generic_work_guard(ptdev, "sched", "handle_tick");

	if (sched->used_csg_slot_count < sched->csg_slot_count && sched->groups.nr_runnable) {
		for (int prio = PANTHOR_CSG_PRIORITY_COUNT - 1; prio >= 0; prio--) {
			list_for_each_entry_safe(group, group_tmp,
						 &sched->groups.runnable[prio], run_node) {
				if (drm_WARN_ON_ONCE(&ptdev->base, group->csg_id >= 0))
					continue;
				if (drm_WARN_ON_ONCE(&ptdev->base, !group_can_run(group)))
					continue;
				if (group->keep_suspended)
					continue;
				ret = panthor_start_group(group);
				if (ret)
					goto out;
				if (sched->used_csg_slot_count == sched->csg_slot_count)
					break;
			}
		}
	}

	/* Check if all slots have been occupied and there are still runnable groups */
	if ((sched->used_csg_slot_count == sched->csg_slot_count) && sched->groups.nr_runnable) {
		struct panthor_group *group_to_evict = get_idle_group_to_evict(sched);

		if (group_to_evict) {
			ret = panthor_stop_group(group_to_evict, !group_can_run(group_to_evict));
			if (ret)
				goto out;
		}
		if (sched->groups.nr_runnable) {
			/* Schedule a tick to do another eviction */
			panthor_sched_queue_tick(sched, msecs_to_jiffies(TICK_INTERVAL_MS));
		}
	}

	ret = check_pending_state_change_requests(sched);

out:
	if (ret)
		panthor_device_schedule_reset(ptdev);

	return ret;
}

/**
 * panthor_am_scheduler_tick() - Process a scheduler tick.
 * @sched: Scheduler.
 */
void panthor_am_scheduler_tick(struct panthor_scheduler *sched)
{
	struct panthor_device *ptdev = sched->ptdev;
	int ret, cookie;

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return;

	if (!pm_runtime_enabled(ptdev->base.dev)) {
		panthor_sched_queue_tick(sched, sched->tick_period);
		goto out_dev_exit;
	}

	ret = panthor_device_resume_and_get(ptdev);
	if (ret == -EACCES) {
		panthor_sched_queue_tick(sched, sched->tick_period);
		goto out_dev_exit;
	}
	if (ret) {
		drm_err(&ptdev->base,
			"%s: panthor_device_resume_and_get failed: %d",
			__func__, ret);
		goto out_dev_exit;
	}

	mutex_lock(&sched->lock);
	if (atomic_read(&ptdev->pm.state) != PANTHOR_DEVICE_PM_STATE_ACTIVE)
		goto out_unlock;

	if (!panthor_has_gpu_access(ptdev))
		goto out_unlock;

	if (panthor_device_reset_is_pending(sched->ptdev))
		goto out_unlock;

	if (panthor_fw_is_hanging(sched->ptdev))
		goto out_unlock;

	ret = handle_tick(sched);
	if (ret)
		goto out_unlock;

	if (sched->used_csg_slot_count) {
		panthor_devfreq_record_busy(sched->ptdev);
		if (!sched->pm.has_ref) {
			/* There can be a scenario where the scheduler tick runs after
			 * IDLE_EVENT has been handled (i.e. Runtime PM reference has been
			 * dropped) and GPU is still idle (which is indicated by FW disabling
			 * DB notification). Avoid taking the Runtime PM reference for such a
			 * scenario, so that Runtime suspend can happen even if another
			 * IDLE_EVENT isn't received.
			 */
			if (!panthor_gpu_db_disabled(ptdev)) {
				pm_runtime_get(ptdev->base.dev);
				sched->pm.has_ref = true;
				sched_queue_delayed_work(sched, csg_reclaim,
					msecs_to_jiffies(sched->reclaim_timer_min_empty_ms));
			} else {
				/* Record the very quick active to idle transition */
				panthor_devfreq_record_idle(sched->ptdev);
			}
		}
		panthor_fw_enable_idle_timer(ptdev);
	}

out_unlock:
	mutex_unlock(&sched->lock);
	pm_runtime_mark_last_busy(ptdev->base.dev);
	pm_runtime_put_autosuspend(ptdev->base.dev);

out_dev_exit:
	drm_dev_exit(cookie);
}

/**
 * panthor_group_eval_syncwait() - Evalaute sync objects for a group
 * @group: Group to evaluate
 *
 * Evaluate sync objects for blocked command stream queues in the group.
 *
 * Return: Bitmask value representing unblocked command stream queues after evaluation.
 */
static int panthor_group_eval_syncwait(struct panthor_group *group)
{
	u32 tested_queues = group->blocked_queues;
	u32 unblocked_queues = 0;

	while (tested_queues) {
		u32 cs_id = ffs(tested_queues) - 1;
		int ret;

		ret = panthor_queue_eval_syncwait(group, cs_id);
		if (ret < 0)
			drm_err(&group->ptdev->base,
				"panthor_queue_eval_syncwait failed: %d", ret);
		if (ret)
			unblocked_queues |= BIT(cs_id);

		tested_queues &= ~BIT(cs_id);
	}

	return unblocked_queues;
}

/**
 * evaluate_sync_objects_on_sleep() - Evaluate sync objects when GPU is in SLEEP
 * @pfile: Panthor file
 *
 * This function must be called after SLEEP completes with scheduler lock held.
 * Caller must ensure that device is not suspended.
 * It evaluates synchronization objects of on-slot groups associated with @pfile
 * if GPU is in SLEEP.
 * Ring CSG doorbell if sync object has unblocked command stream of a group.
 */
static void evaluate_sync_objects_on_sleep(struct panthor_file *pfile)
{
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_group *group;
	unsigned long i;

	lockdep_assert_held(&sched->lock);

	if (drm_WARN_ON(&ptdev->base, !gpool))
		return;

	xa_for_each_marked(&gpool->xa, i, group, GROUP_REGISTERED) {
		const int csg_id = group->csg_id;

		if (csg_id < 0)
			continue;

		/* Go through CS_STATUS_BLOCKED_REASON of command streams for the group
		 * since states might have been updated during SLEEP process.
		 * Evaluate the SYNC_WAIT condition of the blocked command streams.
		 */
		csg_slot_sync_queues_state_locked(ptdev, csg_id);
		if (!panthor_am_group_is_idle(group))
			gpu_write(ptdev, CSF_DOORBELL(group->doorbell_id), 1);
	}
}

void panthor_am_sched_sync_update_eval_blocked_groups_locked(struct panthor_file *pfile)
{
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group, *tmp;
	bool immediate_tick = false;

	lockdep_assert_held(&sched->lock);

	list_for_each_entry_safe(group, tmp, &sched->groups.waiting, wait_node) {
		bool was_idle;
		u32 unblocked_queues;

		/* Skip if the group doesn't belong to the context (pfile)
		 * for which the evaluation is going to be made
		 */
		if (group->pfile != pfile)
			continue;

		was_idle = panthor_am_group_is_idle(group);
		unblocked_queues = panthor_group_eval_syncwait(group);

		if (unblocked_queues) {
			group->blocked_queues &= ~unblocked_queues;

			/* Sync updates from XGS queue could happen when group is off slot */
			if (group->csg_id < 0) {
				if (was_idle) {
					list_move(&group->run_node,
						  &sched->groups.runnable[group->priority]);
					sched->groups.nr_runnable++;
					decrement_idle_off_slot_groups_cnt(group);
				}
				immediate_tick = true;
			} else if (panthor_sched_suspended(ptdev)) {
				immediate_tick = true;
			}
		}

		if (!group->blocked_queues)
			list_del_init(&group->wait_node);
	}

	if (immediate_tick)
		panthor_sched_queue_tick(sched, 0);
}

void panthor_am_sync_update_now(struct panthor_file *pfile)
{
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group;
	unsigned long i;

	trace_panthor_device_generic_work_guard(ptdev, "sched", "panthor_am_sync_update_now");

	guard(mutex)(&sched->lock);
	if (!sched->suspended) {
		if (panthor_gpu_db_disabled(ptdev)) {
			if (panthor_fw_wait_mcu_status_halted(ptdev)) {
				drm_err(&ptdev->base, "failed to wait for sleep to complete");
				return;
			}
			evaluate_sync_objects_on_sleep(pfile);
		} else {
			/* DB notification is enabled (i.e. FW is not in sleep yet), so directly
			 * ring the User Doorbell to notify FW of sync update.
			 */
			xa_for_each_marked(&pfile->groups->xa, i, group, GROUP_REGISTERED) {
				if (group->doorbell_id != (u8)-1) {
					gpu_write(ptdev, CSF_DOORBELL(group->doorbell_id), 1);
					break;
				}
			}
		}
	}

	panthor_am_sched_sync_update_eval_blocked_groups_locked(pfile);
}

/**
 * panthor_am_sched_reset_in_progress() - Check if GPU reset is in progress.
 * @sched: Scheduler.
 * @group: Group.
 *
 * Return: true if reset is in progress, false otherwise.
 */
bool panthor_am_sched_reset_in_progress(struct panthor_scheduler *sched,
	struct panthor_group *group)
{
	return !group->user_submit && atomic_read(&sched->reset.in_progress);
}

void *panthor_am_group_alloc_priv_data(void)
{
	return kzalloc(sizeof(struct panthor_group_priv_data), GFP_KERNEL);
}

/**
 * panthor_am_group_schedule_locked() - Schedule in group, with scheduler lock taken.
 * @group: Group to schedule.
 * @queue_mask: Mask of queues to schedule.
 */
void panthor_am_group_schedule_locked(struct panthor_group *group, u32 queue_mask)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct list_head *queue = &sched->groups.runnable[group->priority];
	bool was_idle;

	lockdep_assert_held(&sched->lock);

	if (!group_can_run(group))
		return;

	/* All updated queues are blocked, no need to wake up the scheduler. */
	if ((queue_mask & group->blocked_queues) == queue_mask)
		return;

	was_idle = panthor_am_group_is_idle(group);
	group->idle_queues &= ~queue_mask;

	/* Don't mess up with the lists if we're in a middle of a reset. */
	if (panthor_am_sched_reset_in_progress(sched, group))
		return;

	if (was_idle && !panthor_am_group_is_idle(group)) {
		if (group->csg_id < 0) {
			list_move_tail(&group->run_node, queue);
			sched->groups.nr_runnable++;
			if (group->state == PANTHOR_CS_GROUP_SUSPENDED)
				decrement_idle_off_slot_groups_cnt(group);
		} else {
			drm_WARN_ON_ONCE(&ptdev->base,
					 (!panthor_sched_suspended(ptdev) ||
					  (group->doorbell_id == (u8)-1)));
			set_bit(group->doorbell_id, sched->user_db_pending_mask);
		}
	}

	panthor_sched_queue_tick(sched, 0);
}

/**
 * panthor_am_group_can_start_stop() - Check if group can be started/stopped
 *                                  via panthor_group_start/stop.
 * @group: Group to be checked.
 *
 * Return: true if group can be started/stopped, false otherwise.
 */
bool panthor_am_group_can_start_stop(struct panthor_group *group)
{
	return !group->user_submit;
}

static bool is_doorbell_connected(struct panthor_device *ptdev)
{
	struct panthor_am_fw_global_user_output_iface *glb_user_output_page =
		panthor_am_fw_get_global_user_output_iface(ptdev);
	u32 doorbell_status = READ_ONCE(glb_user_output_page->doorbell_status);

	return doorbell_status & DOORBELL_CONNECTED;
}

/**
 * panthor_am_sched_resume() - Resume scheduler work.
 * @ptdev: Device.
 */
void panthor_am_sched_resume(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	int user_db_id;

	guard(mutex)(&sched->lock);

	sched->suspended = false;
	for_each_set_bit(user_db_id, sched->user_db_pending_mask, MAX_DOORBELLS) {
		gpu_write(ptdev, CSF_DOORBELL(user_db_id), 1);
		if (is_doorbell_connected(ptdev))
			clear_bit(user_db_id, sched->user_db_pending_mask);
	}

	panthor_sched_watchdog_resume(sched);
}

static void panthor_sched_update_groups_state_on_reset_locked(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 csg_id;

	/* Update the state for all the on-slot groups */
	for_each_in_use_csg(csg_id, sched) {
		struct panthor_am_fw_csg_iface *csg_iface =
			panthor_am_fw_get_csg_iface(ptdev, csg_id);
		struct panthor_group *group = sched->csg_slots[csg_id].group;
		u32 *csg_ack;

		if (!group)
			continue;

		if (drm_WARN_ON_ONCE(&ptdev->base, !csg_iface))
			continue;

		guard(group_ref)(group);
		sched_process_csg_irq_locked(ptdev, csg_id);
		/* Move to the next group if the current group was unbound from the
		 * CSG slot on handling the CSG irq.
		 */
		if (!sched->csg_slots[csg_id].group)
			continue;

		if (csg_slot_has_pending_request(sched, csg_id))
			csg_slot_pending_request_put(sched, csg_id);

		switch (group->state) {
		case PANTHOR_CS_GROUP_ACTIVE:
		case PANTHOR_CS_GROUP_SUSPENDING:
			if (!group_can_run(group))
				mark_group_terminated(group);
			else if (suspend_info_present(csg_iface)) {
				/* CSG_ACK.STATE is expected to be START or RESUME here.
				 * So update the CSG_ACK.STATE to SUSPEND so that FW can detect
				 * the state change when scheduler tries to resume the CSG
				 * after the cold boot of FW, post GPU reset.
				 */
				csg_ack = (u32 *)&csg_iface->output->ack;
				*csg_ack = (*csg_ack & ~CSG_STATE_MASK) | CSG_STATE_SUSPEND;
				mark_group_suspended(group);
			} else {
				mark_group_unrecoverable(group);
			}
			break;
		case PANTHOR_CS_GROUP_RESUMING:
			if (!group_can_run(group) || !suspend_info_present(csg_iface))
				mark_group_unrecoverable(group);
			else
				mark_group_suspended(group);
			break;
		case PANTHOR_CS_GROUP_STARTING:
			if (!group_can_run(group))
				mark_group_terminated(group);
			else {
				group_unbind_locked(group);
				group->state = PANTHOR_CS_GROUP_CREATED;
				list_move_tail(&group->run_node,
					       &sched->groups.runnable[group->priority]);
				sched->groups.nr_runnable++;
			}
			break;
		case PANTHOR_CS_GROUP_TERMINATING:
			mark_group_terminated(group);
			break;
		default:
			break;
		}
	}
}

/**
 * panthor_sched_update_groups_state_on_reset()
 * @ptdev: Device.
 *
 * Update state of groups after GPU reset.
 */
void panthor_sched_update_groups_state_on_reset(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	guard(pm_no_resume)(ptdev);
	mutex_lock(&sched->lock);
	panthor_sched_update_groups_state_on_reset_locked(ptdev);
	mutex_unlock(&sched->lock);
}

static bool check_group_status_after_gpu_suspend(struct panthor_group *group)
{
	const int csg_id = group->csg_id;
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;

	lockdep_assert_held(&sched->lock);

	if (drm_WARN_ON(&ptdev->base, csg_id < 0))
		return false;

	guard(group_ref)(group);
	sched_process_csg_irq_locked(ptdev, csg_id);

	switch (group->state) {
	case PANTHOR_CS_GROUP_ACTIVE:
	case PANTHOR_CS_GROUP_SUSPENDING:
		if (!group_suspend_info_present(group)) {
			drm_warn(&ptdev->base,
				 "suspend_info not present for csg %d, group->state = %u",
				 group->csg_id, group->state);
			mark_group_unrecoverable(group);
			break;
		}
		csg_slot_sync_queues_state_locked(ptdev, csg_id);
		break;
	case PANTHOR_CS_GROUP_TERMINATING:
		/*
		 * FW should have terminated and disabled the CSG on suspend. Allow application to
		 * terminate, while deferring freeing of the CSG iface to the next resume/tick.
		 */
		handle_on_slot_group_destroy_after_suspend(group);
		break;
	default:
		break;
	}

	if (!panthor_am_group_is_idle(group)) {
		if (group->state == PANTHOR_CS_GROUP_ACTIVE)
			set_bit(group->doorbell_id, sched->user_db_pending_mask);
		return true;
	}

	return false;
}

static bool check_groups_status_after_gpu_suspend(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 csg_id;
	bool need_resume = false;

	lockdep_assert_held(&sched->lock);

	/* Reconfirm the idle status of groups */
	for_each_in_use_csg(csg_id, sched) {
		struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
		struct panthor_group *group = csg_slot->group;

		if (!group)
			continue;

		need_resume |= check_group_status_after_gpu_suspend(group);
	}

	if (!panthor_all_groups_idle(ptdev) || sched_has_csg_slot_pending_requests(sched))
		return true;

	return need_resume;
}

/**
 * panthor_am_sched_suspend() - Suspend scheduler work.
 * @ptdev: Device.
 */
int panthor_am_sched_suspend(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	bool need_resume = false;
	int ret;

	guard(pm_no_resume)(ptdev);
	guard(mutex)(&sched->lock);

	sched->suspended_ts = panthor_has_gpu_access(ptdev) ? panthor_gpu_read_timestamp(ptdev) : 0;
	sched->suspended_time_ns = ktime_get_raw_ns();

	/* Protected mode enter ACK must be done first as otherwise FW can
	 * ignore global doorbells.
	 */
	panthor_am_sched_process_protm_events(ptdev);

	ret = panthor_fw_gpu_suspend(ptdev);

	if (panthor_has_gpu_access(ptdev)) {
		/* Flush L2 and LSC caches to make sure suspend state is up-to-date.
		 * If the flush fails, flag all queues for termination.
		 */
		if (ret && panthor_gpu_flush_caches(ptdev, CACHE_CLEAN, CACHE_CLEAN, 0))
			drm_warn(&ptdev->base, "Flush of GPU caches failed after GPU suspend request timeout");
	}

	if (ret || atomic_read(&sched->reset.in_progress)) {
		panthor_sched_update_groups_state_on_reset_locked(ptdev);
		sched->suspended = true;
		return 0;
	}

	panthor_vm_cleanup_unused_sync_buf_array_elems(ptdev);

	/* Reconfirm the idle status of groups */
	need_resume = check_groups_status_after_gpu_suspend(ptdev);

	panthor_sched_watchdog_suspend(sched);

	sched->suspended = true;

	wake_up_all(&sched->sched_waitqueue);

	if (need_resume)
		return -EBUSY;

	return 0;
}

/**
 * panthor_am_sched_term_pending_csgs() - Free all slots pending termination.
 * @ptdev: Device.
 * @sched: Scheduler.
 */
void panthor_am_sched_term_pending_csgs(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{
	u32 num_csgs = sched->csg_slot_count;
	u32 csg_id;

	lockdep_assert_held(&sched->reset.lock);
	lockdep_assert_held(&sched->lock);

	for_each_set_bit(csg_id, sched->csg_slot_term_pending_mask, num_csgs)
		cleanup_csg_iface_on_term_ack(ptdev, csg_id);
	sched->suspended = false;
}

vm_fault_t panthor_am_sched_handle_glb_user_output_fault(struct panthor_file *pfile,
							 struct vm_fault *vmf)
{
	struct page *page;
	pgprot_t pgprot = vmf->vma->vm_page_prot;

	guard(mutex)(&pfile->ptdev->scheduler->lock);

	page = pfile->groups->use_dummy_page_for_glb_user ?
		panthor_fw_get_dummy_glb_user_output_block_page(pfile->ptdev) :
		panthor_fw_get_glb_user_output_block_page(pfile->ptdev);
	/* Use uncached CPU mapping only when GPU device is not coherent */
	if (!pfile->ptdev->coherent)
		pgprot = pgprot_noncached(pgprot);

	return vmf_insert_pfn_prot(vmf->vma, vmf->address, page_to_pfn(page), pgprot);
}

unsigned long
panthor_am_sched_get_glb_user_output_mmap_offset(struct panthor_file *pfile)
{
	return drm_vma_node_start(&pfile->groups->glb_user_output_block_vma_node);
}

/**
 * panthor_am_sched_kick() - Kick group queues.
 * @pfile: Panthor file.
 * @group_handle: Group handle to kick.
 * @queue_mask: Group queues to kick.
 */
void panthor_am_sched_kick(struct panthor_file *pfile, u32 group_handle, u32 queue_mask)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_scheduler *sched = pfile->ptdev->scheduler;
	struct panthor_group *group;

	group = group_from_handle(gpool, group_handle);
	if (!group)
		return;

	if (!group->queue_count) {
		group_put(group);
		return;
	}

	guard(pm_no_resume)(pfile->ptdev);
	mutex_lock(&sched->lock);

	if ((group->csg_id < 0) || panthor_sched_suspended(pfile->ptdev))
		panthor_am_group_schedule_locked(group, queue_mask);
	else
		/* All queues share same doorbell page, so we just need to ring one */
		gpu_write(pfile->ptdev, CSF_DOORBELL(group->doorbell_id), 1);

	mutex_unlock(&sched->lock);

	group_put(group);
}

/**
 * panthor_am_sched_alloc_suspend_buf_mem() - Allocate suspend buffer.
 * @ptdev: Device.
 *
 * Return: A valid pointer in case of success, an ERR_PTR() otherwise.
 */
struct panthor_kernel_bo *
panthor_am_sched_alloc_suspend_buf_mem(struct panthor_device *ptdev)
{
	return panthor_am_fw_alloc_suspend_buf_mem(ptdev);
}

/**
 * panthor_am_sched_alloc_protm_suspend_buf_mem() - Allocate protm suspend buffer.
 * @ptdev: Device.
 *
 * Return: A valid pointer in case of success, an ERR_PTR() otherwise.
 */
struct panthor_kernel_bo *
panthor_am_sched_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev)
{
	return panthor_am_fw_alloc_protm_suspend_buf_mem(ptdev);
}

/**
 * panthor_am_sched_set_user_mmap_offsets() -
 * @group: Group to set offsets for.
 * @group_args: Arguments object to store offsets in.
 * @gid: Group ID allocated from the per-file group pool.
 */
void panthor_am_sched_set_user_mmap_offsets(
	struct panthor_group *group,
	struct drm_panthor_group_create *group_args,
	u32 gid)
{
	group_args->user_io_mmap_offset = PANTHOR_USER_IO_OFFSET(gid - 1);
	group_args->doorbell_mmap_offset = PANTHOR_DOORBELL_OFFSET(gid - 1);
#ifdef CONFIG_ARM64
	if (test_tsk_thread_flag(current, TIF_32BIT)) {
		group_args->user_io_mmap_offset -=
			(DRM_PANTHOR_USER_MMIO_OFFSET_64BIT -
			 DRM_PANTHOR_USER_MMIO_OFFSET_32BIT);
		group_args->doorbell_mmap_offset -=
			(DRM_PANTHOR_USER_MMIO_OFFSET_64BIT -
			 DRM_PANTHOR_USER_MMIO_OFFSET_32BIT);
	}
#endif
}

/**
 * panthor_am_sched_alloc_csg_user_io_mem()
 * @ptdev: Device.
 *
 * Allocate memory for CSG User IO.
 */
struct panthor_kernel_bo *
panthor_am_sched_alloc_csg_user_io_mem(struct panthor_device *ptdev)
{
	return panthor_am_fw_alloc_csg_user_io_mem(ptdev);
}

struct panthor_kernel_bo *
panthor_am_sched_alloc_csg_iface_mem(struct panthor_device *ptdev)
{
	return panthor_am_fw_alloc_csg_iface_mem(ptdev);
}

static void panthor_on_slot_group_destroy(struct panthor_group *group)
{
	lockdep_assert_held(&group->ptdev->scheduler->lock);
	if (panthor_sched_suspended(group->ptdev))
		handle_on_slot_group_destroy_after_suspend(group);
	else if (group->state == PANTHOR_CS_GROUP_ACTIVE)
		panthor_stop_group(group, true);
}

/**
 * panthor_am_group_cleanup() - Cleanup group for destruction.
 * @sched: Scheduler.
 * @group: Group to cleanup.
 */
void panthor_am_group_cleanup(struct panthor_scheduler *sched,
	struct panthor_group *group)
{
	guard(pm_no_resume)(sched->ptdev);
	mutex_lock(&sched->reset.lock);
	mutex_lock(&sched->lock);
	group->destroyed = true;
	if (group->csg_id >= 0)
		panthor_on_slot_group_destroy(group);
	else if (!panthor_am_sched_reset_in_progress(sched, group))
		terminate_off_slot_group(group);
	mutex_unlock(&sched->lock);
	mutex_unlock(&sched->reset.lock);
}

/**
 * panthor_am_sched_set_cs_slot_counts() - Set scheduler max slot counts.
 * @sched: Scheduler.
 */
void panthor_am_sched_set_cs_slot_counts(struct panthor_scheduler *sched)
{
	struct panthor_device *ptdev = sched->ptdev;
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	sched->sb_slot_count = CS_FEATURES_SCOREBOARDS(glb_iface->control->cs_features);
	sched->csg_slot_count = glb_iface->control->group_num;
	sched->cs_slot_count = glb_iface->control->cs_num;
}

/**
 * panthor_am_sched_set_csif_info() - Set CS interface information data.
 * @ptdev: Device.
 * @sched: Scheduler.
 */
void panthor_am_sched_set_csif_info(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);

	ptdev->csif_info.csg_slot_count = sched->csg_slot_count;
	ptdev->csif_info.cs_slot_count = sched->cs_slot_count;
	ptdev->csif_info.scoreboard_slot_count = sched->sb_slot_count;
	ptdev->csif_info.version = glb_iface->control->version;
	ptdev->csif_info.features = glb_iface->control->features;
}

/**
 * panthor_am_sched_csg_mm_init() - Initialize CSG memory management workers.
 * @ptdev: Device.
 * @sched: Scheduler.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_am_sched_csg_mm_init(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{
	int ret;

	ret = csg_reclaim_work_init(ptdev, sched);
	if (ret)
		return ret;

	ptdev->heap_purge_enabled = true;
	return ret;
}

/**
 * panthor_am_sched_check_csg_suspend_and_handle_cs_fault()
 * @ptdev: Device.
 * @csg_suspend_id_bm: Group slot id bit mask. The caller must guarantee this is non-zero.
 *
 * Check if CSG is suspended and, if not, handle any CS faults.
 *
 * Return: true if CSG is suspended, false otherwise.
 */
bool panthor_am_sched_check_csg_suspend_and_handle_cs_fault(struct panthor_device *ptdev,
							 u32 csg_suspend_id_bm)
{
	u32 csg_id;
	struct panthor_am_fw_csg_iface *csg_iface;
	u32 ring_cs_db_mask = 0;
	u32 cs_irq_req, cs_irq_ack, cs_irqs;

	if (drm_WARN_ON_ONCE(&ptdev->base, !csg_suspend_id_bm))
		return false;

	csg_id = __ffs(csg_suspend_id_bm);

	if (drm_WARN_ON(&ptdev->base, csg_id >= ptdev->scheduler->csg_slot_count))
		return false;

	if (drm_WARN_ON(&ptdev->base, !is_power_of_2(csg_suspend_id_bm)))
		return false;

	csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);

	if ((csg_iface->output->ack & CSG_STATE_MASK) == CSG_STATE_SUSPEND)
		return true;

	cs_irq_req = READ_ONCE(csg_iface->output->cs_irq_req);
	cs_irq_ack = READ_ONCE(csg_iface->input->cs_irq_ack);

	cs_irqs = cs_irq_req ^ cs_irq_ack;
	while (cs_irqs) {
		u32 cs_id = ffs(cs_irqs) - 1;
		struct panthor_am_fw_cs_input_iface *cs_iface_input =
			panthor_am_fw_get_cs_iface_input(ptdev, csg_id, cs_id);
		struct panthor_am_fw_cs_output_iface *cs_iface_output =
			panthor_am_fw_get_cs_iface_output(ptdev, csg_id, cs_id);
		u32 req, ack, fault;

		req = cs_iface_input->req;
		ack = cs_iface_output->ack;
		fault = (req ^ ack) &  CS_FAULT;

		if (fault) {
			cs_slot_process_fault_event_locked(ptdev, csg_id, cs_id);
			panthor_fw_update_cs_reqs(ptdev, cs_iface_input, ack, CS_FAULT);
			ring_cs_db_mask |= BIT(cs_id);
		}

		cs_irqs &= ~BIT(cs_id);
	}

	if (ring_cs_db_mask) {
		panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface,
				doorbell_req, doorbell_ack, ring_cs_db_mask);
		panthor_am_fw_ring_csg_doorbells(ptdev, csg_id);
	}

	return false;
}

/**
 * panthor_am_sched_progress_timeout_kcycles_store() - Update the progress timer timeout.
 * @ptdev: Device.
 * @value: Progress timer cycles value in units of 1024 cycles
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_am_sched_progress_timeout_kcycles_store(struct panthor_device *ptdev, u32 value)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_scheduler *sched = ptdev->scheduler;
	int ret, cookie;
	u32 acked;

	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		return ret;

	if (!drm_dev_enter(&ptdev->base, &cookie)) {
		ret = -EBUSY;
		goto drm_dev_failed;
	}

	mutex_lock(&sched->lock);
	glb_iface->progress_timer_kcycles = value;
	glb_iface->input->progress_timer = glb_iface->progress_timer_kcycles;
	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface,
		req, ack, GLB_CFG_PROGRESS_TIMER);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	mutex_unlock(&sched->lock);

	ret = panthor_am_fw_glb_wait_acks(ptdev, GLB_CFG_PROGRESS_TIMER, &acked, FW_REQ_TIMEOUT_MS);
	if (ret)
		drm_err(&ptdev->base, "Progress timer set timedout");

	drm_dev_exit(cookie);

drm_dev_failed:
	pm_runtime_put_autosuspend(ptdev->base.dev);
	return ret;
}

/**
 * panthor_am_sched_set_pwroff_timer_us() - Update the poweroff timer timeout.
 * @ptdev: Device.
 * @value_us: Poweroff timer value in microseconds.
 *
 * Return: 0 on success, a negative error code on failure.
 */
int panthor_am_sched_set_pwroff_timer_us(struct panthor_device *ptdev, u64 value_us)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_scheduler *sched = ptdev->scheduler;
	int ret = 0;

	glb_iface->pwroff_timer_us = value_us;
	if (pm_runtime_get_if_in_use(ptdev->base.dev) <= 0)
		return ret;

	scoped_guard(mutex, &sched->lock) {
		ret = panthor_am_fw_update_glb_pwroff_timer(ptdev, value_us);
		if (ret) {
			drm_err(&ptdev->base, "GLB_CFG_POWEROFF_TIMER request timed out");
			panthor_device_schedule_reset(ptdev);
		}
	}

	pm_runtime_put_autosuspend(ptdev->base.dev);
	return ret;
}

#ifdef CONFIG_DEBUG_FS
static int panthor_am_sched_set_rotation_timer_us(struct panthor_device *ptdev,
							   u64 value_us)
{
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	int cookie;
	int ret = 0;

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return -EBUSY;

	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		goto drm_exit;

	if (panthor_device_reset_is_pending(ptdev)) {
		drm_warn(&ptdev->base,
		"Setting 'rotation_timer_us' while device reset is in progress. Retry!");
		ret = -EAGAIN;
		goto put_autosuspend;
	}

	glb_iface->rotation_timer_us = value_us;
	/*
	 * Triggering a reset as firmware reads and configures the
	 * rotation timer only during cold boot.
	 */
	panthor_device_schedule_reset(ptdev);

put_autosuspend:
	pm_runtime_put_autosuspend(ptdev->base.dev);
drm_exit:
	drm_dev_exit(cookie);

	return ret;
}

#endif
/**
 * panthor_am_sched_unplug() - Unplug scheduler from driver.
 * @ptdev: Device.
 */
void panthor_am_sched_unplug(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 csg_id;

	cancel_delayed_work_sync(&sched->csg_reclaim_work);

	mutex_lock(&sched->lock);

	/* Halt the FW and destroy all the on-slot groups and cleanup the CSG
	 * interface used for those groups.
	 */
#if !IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
	if (!sched->suspended && sched->used_csg_slot_count)
		panthor_fw_gpu_suspend(ptdev);
#endif
	for_each_in_use_csg(csg_id, sched) {
		struct panthor_group *group = sched->csg_slots[csg_id].group;

		if (group)
			handle_on_slot_group_destroy_after_suspend(group);
	}
	for_each_set_bit(csg_id, sched->csg_slot_term_pending_mask, sched->csg_slot_count)
		cleanup_csg_iface_on_term_ack(ptdev, csg_id);

	if (sched->pm.has_ref) {
		pm_runtime_put(ptdev->base.dev);
		sched->pm.has_ref = false;
	}

	mutex_unlock(&sched->lock);
}

static bool update_csg_state(struct drm_printer *p, struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_fw_csg_iface *csg_iface = panthor_fw_get_csg_iface(ptdev, csg_id);
	u32 acked;

	lockdep_assert_held(&sched->lock);

	/* Check if DB notification is disabled */
	if (!panthor_gpu_db_disabled(ptdev)) {
		panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface, req,
				       ack, CSG_STATUS_UPDATE);
		panthor_fw_ring_csg_doorbells(ptdev, csg_id);
		panthor_fw_csg_wait_acks(ptdev, csg_id, CSG_STATUS_UPDATE,
					 &acked, 1000, 0);
		if (!panthor_gpu_db_disabled(ptdev))
			return (acked & CSG_STATUS_UPDATE) != 0;
	}

	/* DB notification is disabled, wait for MCU to get halted.
	 * FW would implicitly update the status of groups before the halt.
	 */
	if (panthor_fw_wait_mcu_status_halted(ptdev)) {
		drm_printf(p, "Wait for MCU halt timed out\n");
		return false;
	}

	return true;
}

static const char *wait_condition_to_string(u32 wait_cond)
{
	switch (wait_cond) {
	case CS_STATUS_WAIT_SYNC_COND_GE:
		return "Greater Than or Equal";
	case CS_STATUS_WAIT_SYNC_COND_LE:
		return "Less Than or Equal";
	case CS_STATUS_WAIT_SYNC_COND_GT:
		return "Greater Than";
	default:
		return "Unknown";
	}
}

static void dump_status_wait(struct drm_printer *p, u32 status_wait)
{
	bool sync_wait = status_wait & CS_STATUS_WAIT_SYNC;

	drm_printf(p, "Scoreboard Mask: 0x%lx\n", CS_STATUS_WAIT_SB_MASK & status_wait);
	drm_printf(p, "Scoreboard Source: 0x%lx\n",
		   (CS_STATUS_WAIT_SB_SRC_MASK & status_wait) >> CS_STATUS_WAIT_SB_SRC_SHIFT);
	drm_printf(p, "PROTM_PEND: %s\n",
		   (status_wait & CS_STATUS_WAIT_PROTM) ? "Waiting" : "Not waiting");
	drm_printf(p, "SYNC_WAIT: %s\n", sync_wait ? "Waiting" : "Not waiting");
	if (sync_wait)
		drm_printf(p, "Wait condition: %s\n",
			   wait_condition_to_string((status_wait & CS_STATUS_WAIT_SYNC_COND_MASK)));
}

static const char *blocked_reason_to_string(u32 reason)
{
	switch (reason) {
	case CS_STATUS_BLOCKED_REASON_UNBLOCKED:
		return "UNBLOCKED";
	case CS_STATUS_BLOCKED_REASON_SB_WAIT:
		return "SB_WAIT";
	case CS_STATUS_BLOCKED_REASON_SYNC_WAIT:
		return "SYNC_WAIT";
	case CS_STATUS_BLOCKED_REASON_DEFERRED:
		return "DEFERRED";
	case CS_STATUS_BLOCKED_REASON_RESOURCE:
		return "RESOURCE";
	case CS_STATUS_BLOCKED_REASON_FLUSH:
		return "FLUSH";
	default:
		return "Unknown Reason";
	}
}

/* Number of nearby commands around the "extract_ptr" of GPU queues.
 *
 *     [cmd_ptr - MAX_NR_NEARBY_INSTR, cmd_ptr + MAX_NR_NEARBY_INSTR].
 */
#define MAX_NR_NEARBY_INSTR 32

#define INSTR_BYTES 8

static void dump_queue_instr(struct drm_printer *p, struct panthor_group *group, u32 cs_i)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_queue *queue;
	struct panthor_fw_cs_output_iface *cs_iface_output;
	u64 cmd_ptr, cs_insert, cs_extract;
	u64 byte_offset, instr_offset, instr_start, instr_end, gpu_va;
	struct panthor_gem_object *bo;
	struct iosys_map map;
	const u64 *instrbuf;
	size_t instrbuf_size;
	u32 nr_instrs;
	int csg_id = group->csg_id;

	if (drm_WARN_ON_ONCE(&ptdev->base, csg_id < 0 ||
			     csg_id >= ptdev->scheduler->csg_slot_count))
		return;

	if (drm_WARN_ON_ONCE(&ptdev->base, cs_i >= group->queue_count))
		return;

	queue = group->queues[cs_i];
	if (!queue)
		return;

	cs_iface_output = panthor_fw_get_cs_iface_output(ptdev, csg_id, cs_i);

	cs_insert = queue->iface.input->insert;
	cs_extract = queue->iface.output->extract;
	cmd_ptr = cs_iface_output->status_cmd_ptr;

	if (cs_insert == cs_extract) {
		drm_printf(p, "Queue %u Ring Buffer is Empty\n", cs_i);
		return;
	}

	bo = panthor_vm_get_bo_for_va(group->vm, cmd_ptr, &byte_offset);
	if (IS_ERR(bo))
		return;

	if (drm_gem_vmap(&bo->base, &map)) {
		drm_gem_object_put(&bo->base);
		return;
	}

	if (&bo->base == queue->ringbuf->obj)
		nr_instrs = MAX_NR_NEARBY_INSTR;
	else /* linear buffer */
		nr_instrs = 1;

	instr_offset = byte_offset / INSTR_BYTES;
	instrbuf_size = bo->base.size / INSTR_BYTES;
	instr_start = clamp_t(u64, instr_offset - (nr_instrs - 1), 0, instr_offset);
	instr_end = min(instr_offset + nr_instrs + 1, instrbuf_size);
	instrbuf = map.vaddr;

	/* GPU VA of the first instruction in the output. */
	gpu_va = cmd_ptr - (instr_offset - instr_start) * INSTR_BYTES;

	drm_printf(p,
		   "Queue %u %s Buffer Dump:\n",
		   cs_i,
		   (&bo->base == queue->ringbuf->obj) ? "Ring" : "Linear");

	while (instr_start < instr_end) {
		u64 val[4] = {0};
		size_t remaining = instr_end - instr_start;
		size_t read_count = remaining >= 4 ? 4 : remaining;

		for (int j = 0; j < read_count; j++)
			val[j] = instrbuf[instr_start++];

		drm_printf(p,
			   "0x%08llx: 0x%016llx 0x%016llx 0x%016llx 0x%016llx\n",
			   gpu_va, val[0], val[1], val[2], val[3]);

		gpu_va += 4 * INSTR_BYTES;
	}

	drm_gem_vunmap(&bo->base, &map);
	drm_gem_object_put(&bo->base);
}

static void dump_group_state(struct drm_printer *p, struct panthor_group *group)
{
	for (u32 i = 0; i < group->queue_count; i++) {
		if (!group->queues[i])
			continue;

		struct panthor_fw_cs_input_iface *cs_iface_input =
			panthor_fw_get_cs_iface_input(group->ptdev, group->csg_id, i);
		struct panthor_fw_cs_output_iface *cs_iface_output =
			panthor_fw_get_cs_iface_output(group->ptdev, group->csg_id, i);
		u64 wait_sync_value = (u64)cs_iface_output->status_wait_sync_value;
		u64 wait_sync_addr = U64_MAX;
		u64 wait_sync_live_value = U64_MAX;
		bool sync64 = !!(cs_iface_output->status_wait & CS_STATUS_WAIT_SYNC_64B);

		if (sync64)
			wait_sync_value |= ((u64)cs_iface_output->status_wait_sync_value_hi << 32);

		drm_printf(p,
			   "Queue %u Ring-Buffer base 0x%llx Insert offset 0x%llx Extract offset 0x%llx\n",
			   i, cs_iface_input->ringbuf_base,
			   group->queues[i]->iface.input->insert,
			   group->queues[i]->iface.output->extract);
		drm_printf(p,
			   "CMD_PTR: 0x%llx\nResource Requests: 0x%x\n",
			   cs_iface_output->status_cmd_ptr,
			   cs_iface_output->status_req_resource);
		dump_status_wait(p, cs_iface_output->status_wait);
		if (cs_iface_output->status_blocked_reason == CS_STATUS_BLOCKED_REASON_SYNC_WAIT) {
			struct panthor_syncobj *syncobj =
				panthor_syncobj_create(group->ptdev, group->vm,
						       cs_iface_output->status_wait_sync_offset,
						       sync64);

			if (!IS_ERR(syncobj)) {
				wait_sync_live_value = panthor_syncobj_get_value(syncobj);
				panthor_syncobj_release(syncobj);
			}

			wait_sync_addr =
				panthor_vm_get_sync_bo_gpu_va(group->vm,
					cs_iface_output->status_wait_sync_offset);
		}

		drm_printf(p,
			   "Wait Sync Offset: 0x%llx\nWait Sync Addr: 0x%llx\nWait Sync Value: 0x%llx\nWait Sync Live Value: 0x%llx\nScoreboards: 0x%x\nBlocked Reason: %s\n",
			   cs_iface_output->status_wait_sync_offset,
			   wait_sync_addr,
			   wait_sync_value,
			   wait_sync_live_value,
			   cs_iface_output->status_scoreboards,
			   blocked_reason_to_string(cs_iface_output->status_blocked_reason));
		dump_queue_instr(p, group, i);
	}
}

static bool panthor_am_sched_signal_group(struct drm_printer *p, struct panthor_group *group)
{
	if (!group->eventfd_group_state_ctx)
		return false;

	group->dump_info = true;
	eventfd_signal(group->eventfd_group_state_ctx);
	drm_printf(p, "group: %d, csg: %d - group eventfd signalled\n", group->handle,
		   group->csg_id);

	return true;
}

#ifdef CONFIG_DEBUG_FS
static int rotation_timer_us_get(void *data, u64 *val)
{
	struct panthor_device *ptdev = to_panthor_device(data);
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	*val = glb_iface->rotation_timer_us;
	return 0;
}

static int rotation_timer_us_set(void *data, u64 val)
{
	struct panthor_device *ptdev = to_panthor_device(data);

	return panthor_am_sched_set_rotation_timer_us(ptdev, val);
}

DEFINE_DEBUGFS_ATTRIBUTE(panthor_am_debugfs_rotation_timer_fops,
			 rotation_timer_us_get, rotation_timer_us_set,
			 "%llu\n");

void panthor_am_sched_debugfs_init(struct drm_minor *minor)
{
	debugfs_create_file("csg_rotation_timer_us", 0644, minor->debugfs_root,
			    minor->dev, &panthor_am_debugfs_rotation_timer_fops);
}

#endif /* CONFIG_DEBUG_FS */
void panthor_am_sched_prepare_for_vm_destruction(struct panthor_device *ptdev,
						 struct list_head *vm_groups_list)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group;
	unsigned long timeout = msecs_to_jiffies(CSG_TERMINATE_TIMEOUT_MS);
	bool iterate_again;

	do {
		mutex_lock(&sched->lock);
		iterate_again = false;
		list_for_each_entry(group, vm_groups_list, vm_node) {
			if (group->destroyed)
				continue;

			group_get(group);
			mutex_unlock(&sched->lock);
			panthor_group_destroy(group->pfile, group->handle);
			mutex_lock(&sched->lock);
			group_put(group);

			iterate_again = true;
			break;
		}
		mutex_unlock(&sched->lock);
	} while (iterate_again);

	if (!wait_event_timeout(sched->sched_waitqueue, list_empty(vm_groups_list),
				timeout)) {
		panthor_device_schedule_reset(ptdev);
		/* Wait for the reset to complete to be sure that on-slot groups of the VM
		 * have been terminated
		 */
		flush_work(&ptdev->reset.work);
	}
}

void panthor_am_sched_dump_vm_group_gpuq(struct panthor_device *ptdev, struct panthor_vm *vm)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 num_csgs = sched->csg_slot_count;
	u32 csg_id;

	guard(mutex)(&sched->lock);

	for_each_set_bit(csg_id, sched->csg_slot_inuse_mask, num_csgs) {
		struct panthor_am_fw_csg_iface *csg_iface;
		struct panthor_group *group = sched->csg_slots[csg_id].group;

		if (!group)
			continue;

		if (group->vm != vm)
			continue;

		/* We dump the group state even if outdated. */
		if (!update_csg_state(&ptdev->printer, ptdev, csg_id))
			drm_printf(&ptdev->printer,
				   "Status update request timed out for CSG %u\n",
				   csg_id);

		csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);

		drm_printf(&ptdev->printer,
			   "Client ID 0x%llx PID %d Process Name %s\n",
			   panthor_vm_client_id(group->vm),
			   group->task_info.pid, group->task_info.comm);
		drm_printf(&ptdev->printer,
			   "Group %u CSG %u Run State %d Priority %u CSG_STATUS_EP_CURRENT 0x%x CSG_STATUS_EP_REQ 0x%x EMPTY_STATUS 0x%llx\n",
			   group->handle, csg_id, group->state, group->priority,
			   csg_iface->output->status_endpoint_current,
			   csg_iface->output->status_endpoint_req,
			   ((u64)csg_iface->output->empty_status
			    << EMPTY_CFG_TS_SCALE_LOG2));
		dump_group_state(&ptdev->printer, group);
	}
}

void panthor_am_sched_signal_groups(struct panthor_device *ptdev, struct panthor_vm *vm)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 num_csgs = sched->csg_slot_count;
	u32 csg_id;

	guard(mutex)(&sched->lock);

	for_each_set_bit(csg_id, sched->csg_slot_inuse_mask, num_csgs) {
		struct panthor_group *group = sched->csg_slots[csg_id].group;

		if (!group)
			continue;

		if (group->vm != vm)
			continue;

		drm_printf(&ptdev->printer, "Client ID 0x%llx PID %d Process Name %s ",
			   panthor_vm_client_id(group->vm), group->task_info.pid,
			   group->task_info.comm);

		if (panthor_am_sched_signal_group(&ptdev->printer, group))
			break;
	}
}

void panthor_sched_register_gpu_metrics(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 csg_id;

	guard(mutex)(&sched->lock);

	for_each_in_use_csg(csg_id, sched) {
		struct panthor_group *group = sched->csg_slots[csg_id].group;

		if (group && group->csg_id >= 0)
			panthor_gpu_metrics_csg_assigned(ptdev, group->csg_id, group->aid);
	}
}

void panthor_sched_deregister_gpu_metrics(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 csg_id;

	guard(mutex)(&sched->lock);

	for_each_in_use_csg(csg_id, sched) {
		struct panthor_group *group = sched->csg_slots[csg_id].group;

		if (group && group->csg_id >= 0)
			panthor_gpu_metrics_csg_unassigned(ptdev, group->csg_id);
	}
}

void panthor_am_sched_handle_protm_fault(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_am_fw_csg_iface *csg_iface;
	u32 csg_id;

	guard(mutex)(&sched->lock);

	if (!sched->protected_mode)
		return;

	for_each_in_use_csg(csg_id, sched) {
		struct panthor_group *group = sched->csg_slots[csg_id].group;

		if (drm_WARN_ON_ONCE(&ptdev->base, !group))
			continue;

		csg_iface = panthor_am_fw_get_csg_iface(group->ptdev, group->csg_id);
		if (drm_WARN_ON_ONCE(&ptdev->base, !csg_iface))
			continue;

		/* CSGs not executing in protected mode will have the suspend_info set */
		if (!suspend_info_present(csg_iface) &&
		   (gpu_read(ptdev, GPU_CTRL_REG(ptdev, GPU_STATUS)) & GPU_STATUS_PROTM_ACTIVE))
			panthor_group_set_fatal(group, GENMASK(group->queue_count - 1, 0));
	}
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/panthor_sched.c"
#include "tests/mocks/am/panthor_mock_sched_am.c"
#include "tests/panthor_sched_am.c"
#endif
