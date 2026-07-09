// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora ltd. */

#include <drm/drm_drv.h>
#include <drm/drm_exec.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/gpu_scheduler.h>
#include <drm/panthor_drm.h>

#include <linux/build_bug.h>
#include <linux/clk.h>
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
#include "../panthor_fw_common.h"
#include "../panthor_gem.h"
#include "../panthor_gpu.h"
#include "../panthor_gpu_metrics.h"
#include "../panthor_heap.h"
#include "../panthor_hw.h"
#include "../panthor_mmu.h"
#include "../panthor_props.h"
#include "../panthor_regs.h"
#include "../panthor_sched.h"
#include "../panthor_sched_common.h"
#include "../panthor_syncobj.h"
#include "../panthor_trace.h"

#include "panthor_fw.h"
#include "panthor_fw_iface.h"
#include "panthor_sched.h"
/**
 * DOC: Scheduler
 *
 * Mali CSF hardware adopts a firmware-assisted scheduling model, where
 * the firmware takes care of scheduling aspects, to some extent.
 *
 * The scheduling happens at the scheduling group level, each group
 * contains 1 to N queues (N is FW/hardware dependent, and exposed
 * through the firmware interface). Each queue is assigned a command
 * stream ring buffer, which serves as a way to get jobs submitted to
 * the GPU, among other things.
 *
 * The firmware can schedule a maximum of M groups (M is FW/hardware
 * dependent, and exposed through the firmware interface). Passed
 * this maximum number of groups, the kernel must take care of
 * rotating the groups passed to the firmware so every group gets
 * a chance to have its queues scheduled for execution.
 *
 * The current implementation only supports with kernel-mode queues.
 * In other terms, userspace doesn't have access to the ring-buffer.
 * Instead, userspace passes indirect command stream buffers that are
 * called from the queue ring-buffer by the kernel using a pre-defined
 * sequence of command stream instructions to ensure the userspace driver
 * always gets consistent results (cache maintenance,
 * synchronization, ...).
 *
 * We rely on the drm_gpu_scheduler framework to deal with job
 * dependencies and submission. As any other driver dealing with a
 * FW-scheduler, we use the 1:1 entity:scheduler mode, such that each
 * entity has its own job scheduler. When a job is ready to be executed
 * (all its dependencies are met), it is pushed to the appropriate
 * queue ring-buffer, and the group is scheduled for execution if it
 * wasn't already active.
 *
 * Kernel-side group scheduling is timeslice-based. When we have less
 * groups than there are slots, the periodic tick is disabled and we
 * just let the FW schedule the active groups. When there are more
 * groups than slots, we let each group a chance to execute stuff for
 * a given amount of time, and then re-evaluate and pick new groups
 * to schedule. The group selection algorithm is based on
 * priority+round-robin.
 *
 * Even though user-mode queues is out of the scope right now, the
 * current design takes them into account by avoiding any guess on the
 * group/queue state that would be based on information we wouldn't have
 * if userspace was in charge of the ring-buffer. That's also one of the
 * reason we don't do 'cooperative' scheduling (encoding FW group slot
 * reservation as dma_fence that would be returned from the
 * drm_gpu_scheduler::prepare_job() hook, and treating group rotation as
 * a queue of waiters, ordered by job submission order). This approach
 * would work for kernel-mode queues, but would make user-mode queues a
 * lot more complicated to retrofit.
 */

#ifdef CONFIG_DRM_PANTHOR_GPU_ENTER_PROTM_TIMEOUT_US
#define GPU_ENTER_PROTM_TIMEOUT_US CONFIG_DRM_PANTHOR_GPU_ENTER_PROTM_TIMEOUT_US
#else
#define GPU_ENTER_PROTM_TIMEOUT_US		500000
#endif

#define for_each_in_use_csg(csg_id, sched) \
	for (csg_id = 0; csg_id < (sched)->csg_slot_count; csg_id++)

struct panthor_group_priv_data {
	/** @tiler_oom: Mask of queues that have a tiler OOM event to process. */
	atomic_t tiler_oom;
};

static int panthor_csf_sched_wait_enter_protm(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	u32 status;

	lockdep_assert_held(&ptdev->scheduler->lock);

	/* Poll for the entry of protected mode.
	 * GLB_PROTM_EXIT is also checked as it may happen that FW enters and exits
	 * protected mode very quickly and so the GPU_STATUS_PROTM_ACTIVE bit is
	 * seen as 0 throughout the polling.
	 */
	if (gpu_read_poll_timeout(ptdev, GPU_CTRL_REG(ptdev, GPU_STATUS), status,
				  (status & GPU_STATUS_PROTM_ACTIVE) ||
				  ((glb_iface->input->req ^ glb_iface->output->ack) &
				   GLB_PROTM_EXIT), 10, GPU_ENTER_PROTM_TIMEOUT_US)) {
		drm_err(&ptdev->base, "Wait for protected mode enter timed out");
		trace_panthor_mem_protm_enter_failed(ptdev);
		return -ETIMEDOUT;
	}

	trace_panthor_mem_protm_entered(ptdev);

	return 0;
}

static int glb_protm_enter(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface;
	u32 acked;
	int ret;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (!ptdev->scheduler->protm_enter_pending)
		return 0;

	down_write(&ptdev->protm.sync_lock);
	glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack, GLB_PROTM_ENTER);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	ret = panthor_csf_fw_glb_wait_acks(ptdev, GLB_PROTM_ENTER, &acked, FW_REQ_TIMEOUT_MS);
	if (ret) {
		drm_err(&ptdev->base, "FW protm enter timeout, scheduling a reset");
		up_write(&ptdev->protm.sync_lock);
		return ret;
	}

	/* Wait for the GPU to actually enter protected mode.
	 * There would be some time gap between FW sending the
	 * ACK for GLB_PROTM_ENTER and GPU entering protected mode.
	 */
	ret = panthor_csf_sched_wait_enter_protm(ptdev);
	up_write(&ptdev->protm.sync_lock);
	ptdev->scheduler->protm_enter_pending = false;
	ptdev->scheduler->protected_mode = true;
	return ret;
}

static u64 csg_slot_get_endpoint_req(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_csf_fw_csg_iface *csg_iface;

	csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
	if (ptdev->fw->iface_ops->get_csf_version(ptdev) >= CSF_IFACE_VERSION(4, 0, 0))
		return csg_iface->input->endpoint_req2;
	else
		return csg_iface->input->endpoint_req;
}

static void csg_slot_update_endpoint_req(struct panthor_device *ptdev,
					 u32 csg_id, u64 value, u64 mask)
{
	struct panthor_csf_fw_csg_iface *csg_iface;

	csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
	if (ptdev->fw->iface_ops->get_csf_version(ptdev) >= CSF_IFACE_VERSION(4, 0, 0))
		panthor_fw_update_reqs64(ptdev->fw_cs_iface_lock, csg_iface,
				endpoint_req2, value, mask);
	else
		panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface,
				endpoint_req, value, mask);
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

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, group->csg_id != -1 || csg_id >= MAX_CSGS ||
			ptdev->scheduler->csg_slots[csg_id].group))
		return -EINVAL;

	ret = panthor_vm_active(group->vm);
	if (ret)
		return ret;

	csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	group_get(group);
	group->csg_id = csg_id;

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
	panthor_vm_add_group_to_list(group->vm, &group->vm_node);

	return 0;
}

/**
 * group_unbind_locked() - Unbind a group from a slot.
 * @group: Group to unbind.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
group_unbind_locked(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_csg_slot *slot;
	struct panthor_group_priv_data *priv_data = group->priv;
	u32 csg_id = group->csg_id;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, csg_id < 0 || csg_id >= MAX_CSGS))
		return -EINVAL;

	if (drm_WARN_ON(&ptdev->base, group->state == PANTHOR_CS_GROUP_ACTIVE))
		return -EINVAL;

	slot = &ptdev->scheduler->csg_slots[csg_id];
	panthor_vm_idle(group->vm);
	group->csg_id = -1;

	panthor_vm_remove_group_from_list(group->vm, &group->vm_node);
	panthor_gpu_metrics_csg_unassigned(ptdev, csg_id);

	/* Tiler OOM events will be re-issued next time the group is scheduled. */
	atomic_set(&priv_data->tiler_oom, 0);
	cancel_work(&group->tiler_oom_work);

	group->doorbell_id = -1;

	/* Unmap the dummy doorbell page (if mapped) */
	unmap_mapping_range(ptdev->base.anon_inode->i_mapping,
			    PANTHOR_DOORBELL_OFFSET(group->gid - 1), 0, 1);

	slot->group = NULL;

	group_put(group);
	return 0;
}

/**
 * cs_slot_prog_locked() - Program a queue slot
 * @ptdev: Device.
 * @csg_id: Group slot ID.
 * @cs_id: Queue slot ID.
 * @protm_ack: Acknowledge pending protected mode queues
 *
 * Program a queue slot with the queue information so things can start being
 * executed on this queue.
 *
 * The group slot must have a group bound to it already (group_bind_locked()).
 */
static void
cs_slot_prog_locked(struct panthor_device *ptdev, u32 csg_id, u32 cs_id, bool protm_ack)
{
	struct panthor_group * const group = ptdev->scheduler->csg_slots[csg_id].group;
	struct panthor_queue *queue = group->queues[cs_id];
	struct panthor_csf_fw_cs_iface *cs_iface = panthor_csf_fw_get_cs_iface(ptdev,
									csg_id, cs_id);

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (protm_ack && (group->protm_queues & BIT(cs_id))) {
		panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, cs_iface,
				req, cs_iface->output->ack, CS_PROTM_PENDING);
		group->protm_queues &= ~BIT(cs_id);
		ptdev->scheduler->protm_enter_pending = true;

		trace_panthor_mem_protm_requested(ptdev);
		return;
	}

	queue->iface.input->extract = queue->iface.output->extract;
	drm_WARN_ON(&ptdev->base, queue->iface.input->insert < queue->iface.input->extract);

	cs_iface->input->ringbuf_base = panthor_kernel_bo_gpuva(queue->ringbuf);
	cs_iface->input->ringbuf_size = queue->ringbuf_size;
	cs_iface->input->ringbuf_input = queue->iface.input_fw_va;
	cs_iface->input->ringbuf_output = queue->iface.output_fw_va;
	cs_iface->input->config = CS_CONFIG_PRIORITY(queue->priority) |
				  CS_CONFIG_DOORBELL(group->doorbell_id);
	cs_iface->input->ack_irq_mask = ~0;
	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, cs_iface, req,
			       CS_IDLE_SYNC_WAIT |
			       CS_IDLE_EMPTY |
			       CS_STATE_START |
			       CS_EXTRACT_EVENT,
			       CS_IDLE_SYNC_WAIT |
			       CS_IDLE_EMPTY |
			       CS_STATE_MASK |
			       CS_EXTRACT_EVENT);
	cs_iface->input->instr_config = CS_INSTR_CONFIG_JASID(panthor_vm_jasid(group->vm)) |
		CS_INSTR_CONFIG_EVENT_SIZE(queue->trace_event_size) |
		CS_INSTR_CONFIG_EVENT_STATE(queue->trace_event_state);
	cs_iface->input->instrbuf_size = queue->tracebuf ? queue->tracebuf->obj->size : 0;
	cs_iface->input->instrbuf_base = queue->tracebuf ? queue->tracebuf->va_node->start : 0;
	cs_iface->input->instrbuf_offset_ptr = queue->trace_buffer_offset_ptr;

	if (queue->iface.input->insert != queue->iface.input->extract && queue->timeout_suspended) {
		drm_sched_resume_timeout(&queue->scheduler, queue->remaining_time);
		queue->timeout_suspended = false;
	}
}

/**
 * cs_slot_reset_locked() - Reset a queue slot
 * @ptdev: Device.
 * @csg_id: Group slot.
 * @cs_id: Queue slot.
 *
 * Change the queue slot state to STOP and suspend the queue timeout if
 * the queue is not blocked.
 *
 * The group slot must have a group bound to it (group_bind_locked()).
 */
static int
cs_slot_reset_locked(struct panthor_device *ptdev, u32 csg_id, u32 cs_id)
{
	struct panthor_csf_fw_cs_iface *cs_iface;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = sched->csg_slots[csg_id].group;
	struct panthor_queue *queue = group->queues[cs_id];

	cs_iface = panthor_csf_fw_get_cs_iface(ptdev, csg_id, cs_id);
	lockdep_assert_held(&ptdev->scheduler->lock);

	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, cs_iface, req,
			       CS_STATE_STOP,
			       CS_STATE_MASK);

	/* If the queue is blocked, we want to keep the timeout running, so
	 * we can detect unbounded waits and kill the group when that happens.
	 */
	if (!(group->blocked_queues & BIT(cs_id)) && !queue->timeout_suspended) {
		queue->remaining_time = drm_sched_suspend_timeout(&queue->scheduler);
		queue->timeout_suspended = true;
		down_read(&sched->job_timeout_lock);
		WARN_ON(queue->remaining_time > sched->job_timeout);
		up_read(&sched->job_timeout_lock);
	}

	return 0;
}

/**
 * csg_slot_sync_priority_locked() - Synchronize the group slot priority
 * @ptdev: Device.
 * @csg_id: Group slot ID.
 *
 * Group slot priority update happens asynchronously. When we receive a
 * %CSG_ENDPOINT_CONFIG, we know the update is effective, and can
 * reflect it to our panthor_csg_slot object.
 */
static void
csg_slot_sync_priority_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_csg_slot *csg_slot = &ptdev->scheduler->csg_slots[csg_id];

	lockdep_assert_held(&ptdev->scheduler->lock);

	csg_slot->priority = CSG_EP_REQ_PRIORITY_GET(
		csg_slot_get_endpoint_req(ptdev, csg_id));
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
	struct panthor_csf_fw_cs_iface *cs_iface =
		panthor_csf_fw_get_cs_iface(group->ptdev, csg_id, cs_id);

	u32 status_wait_cond;

	switch (cs_iface->output->status_blocked_reason) {
	case CS_STATUS_BLOCKED_REASON_UNBLOCKED:
		if (queue->iface.input->insert == queue->iface.output->extract &&
		    cs_iface->output->status_scoreboards == 0)
			group->idle_queues |= BIT(cs_id);
		break;

	case CS_STATUS_BLOCKED_REASON_SYNC_WAIT:
		if (list_empty(&group->wait_node)) {
			list_move_tail(&group->wait_node,
				       &group->ptdev->scheduler->groups.waiting);
		}

		/* The queue is only blocked if there's no deferred operation
		 * pending, which can be checked through the scoreboard status.
		 */
		if (!cs_iface->output->status_scoreboards)
			group->blocked_queues |= BIT(cs_id);

		queue->syncwait.gpu_va = cs_iface->output->status_wait_sync_ptr;
		queue->syncwait.ref = cs_iface->output->status_wait_sync_value;
		status_wait_cond = cs_iface->output->status_wait & CS_STATUS_WAIT_SYNC_COND_MASK;
		queue->syncwait.gt = status_wait_cond == CS_STATUS_WAIT_SYNC_COND_GT;
		if (cs_iface->output->status_wait & CS_STATUS_WAIT_SYNC_64B) {
			u64 sync_val_hi = cs_iface->output->status_wait_sync_value_hi;

			queue->syncwait.sync64 = true;
			queue->syncwait.ref |= sync_val_hi << 32;
		} else {
			queue->syncwait.sync64 = false;
		}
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
 * Queue states are updated on group suspend or STATUS_UPDATE event.
 */
static void csg_slot_sync_queues_state_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_csg_slot *csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;
	u32 i;

	lockdep_assert_held(&ptdev->scheduler->lock);

	group->idle_queues = 0;
	group->blocked_queues = 0;

	for (i = 0; i < group->queue_count; i++) {
		if (group->queues[i])
			cs_slot_sync_queue_state_locked(ptdev, csg_id, i);
	}
}

static void
csg_slot_sync_state_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_csg_slot *csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	struct panthor_csf_fw_csg_iface *csg_iface;
	struct panthor_group *group;
	enum panthor_group_state new_state, old_state;
	u32 csg_state;

	lockdep_assert_held(&ptdev->scheduler->lock);

	csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
	group = csg_slot->group;

	if (!group)
		return;

	old_state = group->state;
	csg_state = csg_iface->output->ack & CSG_STATE_MASK;
	switch (csg_state) {
	case CSG_STATE_START:
	case CSG_STATE_RESUME:
		new_state = PANTHOR_CS_GROUP_ACTIVE;
		break;
	case CSG_STATE_TERMINATE:
		new_state = PANTHOR_CS_GROUP_TERMINATED;
		break;
	case CSG_STATE_SUSPEND:
		new_state = PANTHOR_CS_GROUP_SUSPENDED;
		break;
	default:
		/* The unknown state might be caused by a FW state corruption,
		 * which means the group metadata can't be trusted anymore, and
		 * the SUSPEND operation might propagate the corruption to the
		 * suspend buffers. Flag the group state as unknown to make
		 * sure it's unusable after that point.
		 */
		drm_err(&ptdev->base, "Invalid state on CSG %d (state=%d)",
			csg_id, csg_state);
		new_state = PANTHOR_CS_GROUP_UNKNOWN_STATE;
		break;
	}

	if (old_state == new_state)
		return;

	/* The unknown state might be caused by a FW issue, reset the FW to
	 * take a fresh start.
	 */
	if (new_state == PANTHOR_CS_GROUP_UNKNOWN_STATE)
		panthor_device_schedule_reset(ptdev);

	if (new_state == PANTHOR_CS_GROUP_SUSPENDED)
		csg_slot_sync_queues_state_locked(ptdev, csg_id);

	if (old_state == PANTHOR_CS_GROUP_ACTIVE) {
		u32 i;

		/* Reset the queue slots so we start from a clean
		 * state when starting/resuming a new group on this
		 * CSG slot. No wait needed here, and no ringbell
		 * either, since the CS slot will only be re-used
		 * on the next CSG start operation.
		 */
		for (i = 0; i < group->queue_count; i++) {
			if (group->queues[i])
				cs_slot_reset_locked(ptdev, csg_id, i);
		}
	}

	group->state = new_state;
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
	struct panthor_csf_fw_csg_iface *csg_iface;

	csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
	if (ptdev->fw->iface_ops->get_csf_version(ptdev) >= CSF_IFACE_VERSION(4, 0, 0))
		csg_iface->input->endpoint_req2 = value;
	else {
		drm_WARN_ON(&ptdev->base, value & GENMASK(63, 32));
		csg_iface->input->endpoint_req = (u32)value;
	}
}

static int
csg_slot_prog_locked(struct panthor_device *ptdev, u32 csg_id, u32 priority, bool protm_ack)
{
	struct panthor_csf_fw_csg_iface *csg_iface;
	struct panthor_csg_slot *csg_slot;
	struct panthor_group *group;
	u32 queue_mask = 0, i;
	u64 endpoint_mask = 0;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (priority > MAX_CSG_PRIO)
		return -EINVAL;

	if (drm_WARN_ON(&ptdev->base, csg_id >= MAX_CSGS))
		return -EINVAL;

	csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	group = csg_slot->group;
	if (!group || (group->state == PANTHOR_CS_GROUP_ACTIVE && !protm_ack))
		return 0;

	csg_iface = panthor_csf_fw_get_csg_iface(group->ptdev, csg_id);

	for (i = 0; i < group->queue_count; i++) {
		if (group->queues[i]) {
			cs_slot_prog_locked(ptdev, csg_id, i, protm_ack);
			queue_mask |= BIT(i);
		}
	}

	if (protm_ack)
		ptdev->scheduler->active_protm_group = group;

	csg_iface->input->allow_compute = group->compute_core_mask;
	csg_iface->input->allow_fragment = group->fragment_core_mask;
	csg_iface->input->allow_other = group->tiler_core_mask;
	csg_iface->input->allow_neural = group->neural_core_mask;
	endpoint_mask = CSG_EP_REQ_COMPUTE(group->max_compute_cores) |
			CSG_EP_REQ_FRAGMENT(group->max_fragment_cores) |
			CSG_EP_REQ_TILER(group->max_tiler_cores) |
			CSG_EP_REQ_NEURAL(group->max_neural_cores) |
			CSG_EP_REQ_PRIORITY(priority);

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER)) {
		endpoint_mask |=
			CSG_EP_REQ_COMP_PRI_THRESHOLD(group->comp_pri_threshold) |
			CSG_EP_REQ_COMP_PRI_RATIO(group->comp_pri_ratio);
	}

	csg_slot_set_endpoint_req(ptdev, csg_id, endpoint_mask);

	csg_iface->input->config = panthor_vm_jasid(group->vm);
	csg_iface->input->iter_trace_config = group->handle;

	if (group->suspend_buf)
		csg_iface->input->suspend_buf = panthor_kernel_bo_gpuva(group->suspend_buf);
	else
		csg_iface->input->suspend_buf = 0;

	if (group->protm_suspend_buf) {
		csg_iface->input->protm_suspend_buf =
			panthor_kernel_bo_gpuva(group->protm_suspend_buf);
	} else {
		csg_iface->input->protm_suspend_buf = 0;
	}

	csg_iface->input->dvs_buf = group->dvs_buf;
	csg_iface->input->ack_irq_mask = ~0;
	panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface,
			doorbell_req, doorbell_ack, queue_mask);
	return 0;
}

/**
 * cs_slot_set_fatal() - Set fatal state for queue slot.
 * @group: Queue to set fatal state for.
 * @cs_id: Queue slot to set fatal state for.
 */
static void cs_slot_set_fatal(struct panthor_group *group, u32 cs_id)
{
	panthor_group_set_fatal(group, BIT(cs_id));
}


static const struct panthor_csf_fw_cs_output_iface *
fw_get_cs_output_iface(struct panthor_device *ptdev, u32 csg_id, u32 cs_id)
{
	struct panthor_csf_fw_cs_iface *cs_iface = panthor_csf_fw_get_cs_iface(ptdev, csg_id,
									       cs_id);

	if (!cs_iface)
		return NULL;

	return cs_iface->output;
}

#define PANTHOR_DEFINE_CSF_EVENT_INFO(__type, __msg, __event) \
	PANTHOR_DEFINE_EVENT_INFO(__type, panthor_csf_fw_cs_output_iface, \
				  fw_get_cs_output_iface, __msg, __event)

PANTHOR_DEFINE_CSF_EVENT_INFO(fault, "FAULT", DRM_PANTHOR_QUEUE_FAULT_EVENT);
PANTHOR_DEFINE_CSF_EVENT_INFO(fatal, "FATAL", DRM_PANTHOR_QUEUE_FATAL_EVENT);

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
		panthor_device_schedule_reset(ptdev);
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

	if (group) {
		drm_warn(&ptdev->base, "CS_FAULT: pid=%d, comm=%s\n",
			 group->task_info.pid, group->task_info.comm);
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

static void group_process_tiler_oom(struct panthor_group *group, u32 cs_id)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 renderpasses_in_flight, pending_frag_count;
	struct panthor_heap_pool *heaps = NULL;
	u64 heap_address, new_chunk_va = 0;
	u32 vt_start, vt_end, frag_end;
	int ret, csg_id;

	mutex_lock(&sched->lock);
	csg_id = group->csg_id;
	if (csg_id >= 0) {
		struct panthor_csf_fw_cs_iface *cs_iface;

		cs_iface = panthor_csf_fw_get_cs_iface(ptdev, csg_id, cs_id);
		heaps = panthor_vm_get_heap_pool(group->vm, false);
		heap_address = cs_iface->output->heap_address;
		vt_start = cs_iface->output->heap_vt_start;
		vt_end = cs_iface->output->heap_vt_end;
		frag_end = cs_iface->output->heap_frag_end;
		renderpasses_in_flight = vt_start - frag_end;
		pending_frag_count = vt_end - frag_end;
	}
	mutex_unlock(&sched->lock);

	/* The group got scheduled out, we stop here. We will get a new tiler OOM event
	 * when it's scheduled again.
	 */
	if (unlikely(csg_id < 0))
		return;

	if (IS_ERR(heaps) || frag_end > vt_end || vt_end >= vt_start)
		return;

	/* We do the allocation without holding the scheduler lock to avoid
	 * blocking the scheduling.
	 */
	ret = panthor_heap_grow(heaps,
				heap_address,
				renderpasses_in_flight,
				pending_frag_count, &new_chunk_va);

	/* If the heap context doesn't have memory for us, we want to let the
	 * FW try to reclaim memory by waiting for fragment jobs to land or by
	 * executing the tiler OOM exception handler, which is supposed to
	 * implement incremental rendering.
	 */
	mutex_lock(&sched->lock);
	if (group->user_tiler_oom_handler_enabled &&
	    (pending_frag_count == 0) && (ret == -ENOMEM || ret == -EBUSY)) {
		drm_dbg(&ptdev->base, "Entering incremental rendering for CSG %d CSI %d",
			group->csg_id, cs_id);
	} else if (ret && ret != -EBUSY) {
		drm_warn(&ptdev->base, "Failed to extend the tiler heap");
		panthor_report_tiler_oom_error(group, cs_id);
		panthor_sched_queue_tick(sched, 0);
		panthor_heap_pool_put(heaps);
		mutex_unlock(&sched->lock);
		return;
	}

	csg_id = group->csg_id;
	if (csg_id >= 0) {
		struct panthor_csf_fw_csg_iface *csg_iface;
		struct panthor_csf_fw_cs_iface *cs_iface;

		csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
		cs_iface = panthor_csf_fw_get_cs_iface(ptdev, csg_id, cs_id);

		cs_iface->input->heap_start = new_chunk_va;
		cs_iface->input->heap_end = new_chunk_va;
		panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, cs_iface,
				req, cs_iface->output->ack, CS_TILER_OOM);
		panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface,
				doorbell_req, doorbell_ack, BIT(cs_id));
		panthor_csf_fw_ring_csg_doorbells(ptdev, BIT(csg_id));
	}
	mutex_unlock(&sched->lock);

	/* We allocated a chunck, but couldn't link it to the heap
	 * context because the group was scheduled out while we were
	 * allocating memory. We need to return this chunk to the heap.
	 */
	if (unlikely(csg_id < 0 && new_chunk_va))
		panthor_heap_return_chunk(heaps, heap_address, new_chunk_va);

	panthor_heap_pool_put(heaps);
}

/**
 * panthor_csf_group_tiler_oom_work() - Worker for processing tiler OOM event.
 * @work: Pointer to the work struct to be used for the tiler OOM.
 */
void panthor_csf_group_tiler_oom_work(struct work_struct *work)
{
	struct panthor_group *group =
		container_of(work, struct panthor_group, tiler_oom_work);
	struct panthor_group_priv_data *priv_data = group->priv;
	u32 tiler_oom = atomic_xchg(&priv_data->tiler_oom, 0);

	while (tiler_oom) {
		u32 cs_id = ffs(tiler_oom) - 1;

		group_process_tiler_oom(group, cs_id);
		tiler_oom &= ~BIT(cs_id);
	}

	group_put(group);
}

static void
cs_slot_process_tiler_oom_event_locked(struct panthor_device *ptdev,
				       u32 csg_id, u32 cs_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;
	struct panthor_group_priv_data *priv_data = group->priv;

	lockdep_assert_held(&sched->lock);

	if (drm_WARN_ON(&ptdev->base, !group))
		return;

	atomic_or(BIT(cs_id), &priv_data->tiler_oom);

	/* We don't use group_queue_work() here because we want to queue the
	 * work item to the heap_alloc_wq.
	 */
	group_get(group);
	if (!queue_work(sched->heap_alloc_wq, &group->tiler_oom_work))
		group_put(group);
}

/**
 * cs_slot_process_protm_pending_event_locked() - Process CS_PROTM_PENDING event.
 * @ptdev: Device.
 * @csg_id: Group slot.
 * @cs_id: Queue slot.
 */
static void cs_slot_process_protm_pending_event_locked(struct panthor_device *ptdev,
					   u32 csg_id, u32 cs_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;

	lockdep_assert_held(&sched->lock);

	if (!group)
		return;

	/* No protected memory heap, a user space program tried to
	 * submit a protected mode jobs resulting in the GPU raising
	 * a CS_PROTM_PENDING request.
	 *
	 * This scenario is invalid and the protected mode jobs must
	 * not be allowed to progress.
	 */
	if (drm_WARN_ON_ONCE(&ptdev->base, !ptdev->protm.heap))
		return;

	group->protm_queues |= BIT(cs_id);

	panthor_sched_queue_tick(sched, 0);
}

static bool cs_slot_process_irq_locked(struct panthor_device *ptdev,
				       u32 csg_id, u32 cs_id)
{
	struct panthor_csf_fw_cs_iface *cs_iface;
	u32 req, ack, events;

	lockdep_assert_held(&ptdev->scheduler->lock);

	cs_iface = panthor_csf_fw_get_cs_iface(ptdev, csg_id, cs_id);
	req = cs_iface->input->req;
	ack = cs_iface->output->ack;
	events = (req ^ ack) & CS_EVT_MASK;

	if (events & CS_FATAL)
		cs_slot_process_fatal_event_locked(ptdev, csg_id, cs_id);

	if (events & CS_FAULT)
		cs_slot_process_fault_event_locked(ptdev, csg_id, cs_id);

	if (events & CS_TILER_OOM)
		cs_slot_process_tiler_oom_event_locked(ptdev, csg_id, cs_id);

	if (events & CS_PROTM_PENDING)
		cs_slot_process_protm_pending_event_locked(ptdev, csg_id, cs_id);

	/* We don't acknowledge the TILER_OOM event since its handling is
	 * deferred to a separate work.
	 */
	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, cs_iface, req, ack, CS_FATAL | CS_FAULT);

	return (events & CS_FAULT) != 0;
}

static void csg_slot_sync_idle_state_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_csg_slot *csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	struct panthor_csf_fw_csg_iface *csg_iface;

	lockdep_assert_held(&ptdev->scheduler->lock);

	csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
	csg_slot->idle = csg_iface->output->status_state & CSG_STATUS_STATE_IS_IDLE;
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
	}

	drm_warn(&ptdev->base, "CSG slot %d progress timeout\n", csg_id);

	panthor_sched_queue_tick(sched, 0);
}

/**
 * csg_slot_process_idle_event_locked() - Process CSG_IDLE event.
 * @ptdev: Device.
 * @csg_id: Group slot.
 */
static void csg_slot_process_idle_event_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	lockdep_assert_held(&sched->lock);

	sched->might_have_idle_groups = true;

	/* Schedule a tick so we can evict idle groups and schedule non-idle
	 * ones. This will also update runtime PM and devfreq busy/idle states,
	 * so the device can lower its frequency or get suspended.
	 */
	panthor_sched_queue_tick(sched, 0);
}

static void sched_process_csg_irq_locked(struct panthor_device *ptdev, u32 csg_id)
{
	u32 req, ack, cs_irq_req, cs_irq_ack, cs_irqs, csg_events;
	struct panthor_csf_fw_csg_iface *csg_iface;
	u32 ring_cs_db_mask = 0;

	trace_panthor_device_generic_work_guard(ptdev, "sched", "sched_process_csg_irq_locked");

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, csg_id >= ptdev->scheduler->csg_slot_count))
		return;

	csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
	req = READ_ONCE(csg_iface->input->req);
	ack = READ_ONCE(csg_iface->output->ack);
	cs_irq_req = READ_ONCE(csg_iface->output->cs_irq_req);
	cs_irq_ack = READ_ONCE(csg_iface->input->cs_irq_ack);
	csg_events = (req ^ ack) & CSG_EVT_MASK;

	/* There may not be any pending CSG/CS interrupts to process */
	if (req == ack && cs_irq_req == cs_irq_ack)
		return;

	/* Immediately set IRQ_ACK bits to be same as the IRQ_REQ bits before
	 * examining the CS_ACK & CS_REQ bits. This would ensure that Host
	 * doesn't miss an interrupt for the CS in the race scenario where
	 * whilst Host is servicing an interrupt for the CS, firmware sends
	 * another interrupt for that CS.
	 */
	csg_iface->input->cs_irq_ack = cs_irq_req;

	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req, ack,
			       CSG_SYNC_UPDATE |
			       CSG_IDLE |
			       CSG_PROGRESS_TIMER_EVENT);

	if (csg_events & CSG_IDLE)
		csg_slot_process_idle_event_locked(ptdev, csg_id);

	if (csg_events & CSG_PROGRESS_TIMER_EVENT)
		csg_slot_process_progress_timer_event_locked(ptdev, csg_id);

	cs_irqs = cs_irq_req ^ cs_irq_ack;
	while (cs_irqs) {
		u32 cs_id = ffs(cs_irqs) - 1;

		if (cs_slot_process_irq_locked(ptdev, csg_id, cs_id))
			ring_cs_db_mask |= BIT(cs_id);

		cs_irqs &= ~BIT(cs_id);
	}

	if (csg_events & CSG_SYNC_UPDATE)
		csg_slot_sync_update_locked(ptdev, csg_id);

	if (ring_cs_db_mask) {
		panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface,
				doorbell_req, doorbell_ack, ring_cs_db_mask);
		panthor_csf_fw_ring_csg_doorbells(ptdev, BIT(csg_id));
	}
}

/**
 * sched_process_idle_event_locked() - Process GLB_IDLE event.
 * @ptdev: Device.
 */
static void sched_process_idle_event_locked(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	lockdep_assert_held(&ptdev->scheduler->lock);

	/* Acknowledge the idle event and schedule a tick. */
	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface,
			req, glb_iface->output->ack, GLB_IDLE);
	panthor_sched_queue_tick(ptdev->scheduler, 0);
}

static void sched_process_protm_exit_event_locked(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	lockdep_assert_held(&ptdev->scheduler->lock);

	/* Acknowledge the protm exit and schedule a tick. */
	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface,
			req, glb_iface->output->ack, GLB_PROTM_EXIT);
	panthor_sched_queue_tick(ptdev->scheduler, 0);
	ptdev->scheduler->protected_mode = false;
	ptdev->scheduler->active_protm_group = NULL;

	trace_panthor_mem_protm_exited(ptdev);
}

/**
 * terminate_off_slot_group() - Terminate off-slot group.
 * @group: Off-slot group to terminate.
 */
static void terminate_off_slot_group(struct panthor_group *group)
{
	/* Remove from the run queues, so the scheduler can't pick the
	 * group on the next tick. Groups on slot will be terminated by
	 * the sched_suspend in the device reset operation.
	 */
	group->state = PANTHOR_CS_GROUP_TERMINATED;
	TRACE_PANTHOR_GROUP_STATE(group);

	panthor_group_term(group);
}

/**
 * panthor_csf_sched_mark_grps_in_vm_timedout() - Timeout all groups in this VM.
 * @vm: VM whose groups should be marked timed out.
 *
 * Walk the active CSG slots to find group pools that currently have work on the
 * GPU, then mark every registered group in those pools that belongs to @vm as
 * timed out. This includes both on-slot groups and off-slot groups waiting to be
 * scheduled.
 */
void panthor_csf_sched_mark_grps_in_vm_timedout(struct panthor_vm *vm)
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
				panthor_group_term(iter_group);
			else
				terminate_off_slot_group(iter_group);
		}
	}

	mutex_unlock(&sched->lock);
}

void panthor_csf_sched_term_active_ctx_grps(struct panthor_device *ptdev)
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
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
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

/**
 * panthor_csf_sched_process_global_irq_locked()
 * @ptdev: Device.
 *
 * Process the scheduling part of a global IRQ
 */
void panthor_csf_sched_process_global_irq_locked(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	u32 req, ack, evts;

	lockdep_assert_held(&ptdev->scheduler->lock);

	req = READ_ONCE(glb_iface->input->req);
	ack = READ_ONCE(glb_iface->output->ack);
	evts = (req ^ ack) & GLB_EVT_MASK;

	if (evts & GLB_PROTM_EXIT)
		sched_process_protm_exit_event_locked(ptdev);

	if (evts & GLB_IDLE)
		sched_process_idle_event_locked(ptdev);

	if (evts & GLB_FATAL) {
		drm_warn(&ptdev->base, "FATAL error occurred");
		sched_process_glb_fatal_locked(ptdev);
	}
}
/**
 * panthor_csf_sched_process_csg_events() - Process CSG events.
 * @ptdev: Device.
 * @events: Bitmask of events to process.
 */
void panthor_csf_sched_process_csg_events(struct panthor_device *ptdev, u32 events)
{
	while (events) {
		u32 csg_id = ffs(events) - 1;

		sched_process_csg_irq_locked(ptdev, csg_id);
		events &= ~BIT(csg_id);
	}
}

struct panthor_csg_slots_upd_ctx {
	u32 update_mask;
	u32 timedout_mask;
	struct {
		u32 value;
		u32 mask;
	} requests[MAX_CSGS];
};

static void csgs_upd_ctx_init(struct panthor_csg_slots_upd_ctx *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
}

static void csgs_upd_ctx_queue_reqs(struct panthor_device *ptdev,
				    struct panthor_csg_slots_upd_ctx *ctx,
				    u32 csg_id, u32 value, u32 mask)
{
	if (drm_WARN_ON(&ptdev->base, !mask) ||
	    drm_WARN_ON(&ptdev->base, csg_id >= ptdev->scheduler->csg_slot_count))
		return;

	ctx->requests[csg_id].value = (ctx->requests[csg_id].value & ~mask) | (value & mask);
	ctx->requests[csg_id].mask |= mask;
	ctx->update_mask |= BIT(csg_id);
}

static int csgs_upd_ctx_apply_locked(struct panthor_device *ptdev,
				     struct panthor_csg_slots_upd_ctx *ctx)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 update_slots = ctx->update_mask;

	lockdep_assert_held(&sched->lock);

	if (!ctx->update_mask)
		return 0;

	while (update_slots) {
		struct panthor_csf_fw_csg_iface *csg_iface;
		u32 csg_id = ffs(update_slots) - 1;

		update_slots &= ~BIT(csg_id);
		csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
		panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req,
				       ctx->requests[csg_id].value,
				       ctx->requests[csg_id].mask);
	}

	panthor_csf_fw_ring_csg_doorbells(ptdev, ctx->update_mask);

	update_slots = ctx->update_mask;
	while (update_slots) {
		struct panthor_csf_fw_csg_iface *csg_iface;
		u32 csg_id = ffs(update_slots) - 1;
		u32 req_mask = ctx->requests[csg_id].mask, acked;
		u32 req_val = ctx->requests[csg_id].value;
		int ret;

		update_slots &= ~BIT(csg_id);
		csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);

		ret = panthor_csf_fw_csg_wait_acks(ptdev, csg_id, req_mask,
						&acked, FW_REQ_TIMEOUT_MS,
						(req_val & CSG_STATE_MASK) == CSG_STATE_SUSPEND ?
						BIT(csg_id) : 0);

		if (acked & CSG_ENDPOINT_CONFIG)
			csg_slot_sync_priority_locked(ptdev, csg_id);

		if (acked & CSG_STATE_MASK)
			csg_slot_sync_state_locked(ptdev, csg_id);

		if (acked & CSG_STATUS_UPDATE) {
			csg_slot_sync_queues_state_locked(ptdev, csg_id);
			csg_slot_sync_idle_state_locked(ptdev, csg_id);
		}

		if (ret && acked != req_mask &&
		    ((csg_iface->input->req ^ csg_iface->output->ack) & req_mask) != 0) {
			drm_err(&ptdev->base, "CSG %d update request timedout", csg_id);
			ctx->timedout_mask |= BIT(csg_id);
		}
	}

	if (ctx->timedout_mask)
		return -ETIMEDOUT;

	return 0;
}

struct panthor_sched_tick_ctx {
	struct list_head old_groups[PANTHOR_CSG_PRIORITY_COUNT];
	struct list_head groups[PANTHOR_CSG_PRIORITY_COUNT];
	u32 idle_group_count;
	u32 group_count;
	enum panthor_csg_priority min_priority;
	struct panthor_vm *vms[MAX_CS_PER_CSG];
	u32 as_count;
	bool immediate_tick;
	u32 csg_upd_failed_mask;
};

static bool
tick_ctx_is_full(const struct panthor_scheduler *sched,
		 const struct panthor_sched_tick_ctx *ctx)
{
	return ctx->group_count == sched->csg_slot_count;
}

/**
 * panthor_csf_group_is_idle() - Check if group is idle.
 * @group: Group to check for idle.
 *
 * Return: true if group is idle, false otherwise.
 */
bool panthor_csf_group_is_idle(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	u32 inactive_queues;

	if (group->csg_id >= 0)
		return ptdev->scheduler->csg_slots[group->csg_id].idle;

	inactive_queues = group->idle_queues | group->blocked_queues;
	return hweight32(inactive_queues) == group->queue_count;
}

static bool
slot_is_idle(struct panthor_device *ptdev, int csg_id)
{
	struct panthor_group *group;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (drm_WARN_ON(&ptdev->base, csg_id < 0 || csg_id >= MAX_CSGS))
		return true;

	group = ptdev->scheduler->csg_slots[csg_id].group;
	if (drm_WARN_ON(&ptdev->base, !group))
		return true;

	for (u32 i = 0; i < group->queue_count; i++) {
		struct panthor_csf_fw_cs_iface *cs_iface =
			panthor_csf_fw_get_cs_iface(group->ptdev, group->csg_id, i);
		struct panthor_queue *queue = group->queues[i];

		if (!queue)
			continue;

		if (queue->iface.input->insert != queue->iface.output->extract ||
		    cs_iface->output->status_scoreboards) {
			return false;
		}
	}

	return true;
}

static void
tick_ctx_pick_groups_from_list(const struct panthor_scheduler *sched,
			       struct panthor_sched_tick_ctx *ctx,
			       struct list_head *queue,
			       bool skip_idle_groups,
			       bool owned_by_tick_ctx)
{
	struct panthor_group *group, *tmp;

	if (tick_ctx_is_full(sched, ctx))
		return;

	list_for_each_entry_safe(group, tmp, queue, run_node) {
		u32 i;

		if (!group_can_run(group))
			continue;

		if ((skip_idle_groups || group->state == PANTHOR_CS_GROUP_CREATED) &&
		    panthor_csf_group_is_idle(group))
			continue;

		for (i = 0; i < ctx->as_count; i++) {
			if (ctx->vms[i] == group->vm)
				break;
		}

		if (i == ctx->as_count && ctx->as_count == sched->as_slot_count)
			continue;

		if (!owned_by_tick_ctx)
			group_get(group);

		list_move_tail(&group->run_node, &ctx->groups[group->priority]);
		ctx->group_count++;
		if (panthor_csf_group_is_idle(group))
			ctx->idle_group_count++;

		if (i == ctx->as_count)
			ctx->vms[ctx->as_count++] = group->vm;

		if (ctx->min_priority > group->priority)
			ctx->min_priority = group->priority;

		if (tick_ctx_is_full(sched, ctx))
			return;
	}
}

static void
tick_ctx_insert_old_group(struct panthor_scheduler *sched,
			  struct panthor_sched_tick_ctx *ctx,
			  struct panthor_group *group,
			  bool full_tick)
{
	struct panthor_csg_slot *csg_slot = &sched->csg_slots[group->csg_id];
	struct panthor_group *other_group;

	if (!full_tick) {
		list_add_tail(&group->run_node, &ctx->old_groups[group->priority]);
		return;
	}

	/* Rotate to make sure groups with lower CSG slot
	 * priorities have a chance to get a higher CSG slot
	 * priority next time they get picked. This priority
	 * has an impact on resource request ordering, so it's
	 * important to make sure we don't let one group starve
	 * all other groups with the same group priority.
	 */
	list_for_each_entry(other_group,
			    &ctx->old_groups[csg_slot->group->priority],
			    run_node) {
		struct panthor_csg_slot *other_csg_slot = &sched->csg_slots[other_group->csg_id];

		if (other_csg_slot->priority > csg_slot->priority) {
			list_add_tail(&csg_slot->group->run_node, &other_group->run_node);
			return;
		}
	}

	list_add_tail(&group->run_node, &ctx->old_groups[group->priority]);
}

static void
tick_ctx_init(struct panthor_scheduler *sched,
	      struct panthor_sched_tick_ctx *ctx,
	      bool full_tick)
{
	struct panthor_device *ptdev = sched->ptdev;
	struct panthor_csg_slots_upd_ctx upd_ctx;
	int ret;
	u32 i;

	memset(ctx, 0, sizeof(*ctx));
	csgs_upd_ctx_init(&upd_ctx);

	ctx->min_priority = PANTHOR_CSG_PRIORITY_COUNT;
	for (i = 0; i < ARRAY_SIZE(ctx->groups); i++) {
		INIT_LIST_HEAD(&ctx->groups[i]);
		INIT_LIST_HEAD(&ctx->old_groups[i]);
	}

	for (i = 0; i < sched->csg_slot_count; i++) {
		struct panthor_csg_slot *csg_slot = &sched->csg_slots[i];
		struct panthor_group *group = csg_slot->group;
		struct panthor_csf_fw_csg_iface *csg_iface;

		if (!group)
			continue;

		csg_iface = panthor_csf_fw_get_csg_iface(ptdev, i);
		group_get(group);

		/* If there was unhandled faults on the VM, force processing of
		 * CSG IRQs, so we can flag the faulty queue.
		 */
		if (panthor_vm_has_unhandled_faults(group->vm)) {
			sched_process_csg_irq_locked(ptdev, i);

			/* No fatal fault reported, flag all queues as faulty. */
			if (!group->fatal_queues)
				panthor_group_set_fatal(group, GENMASK(group->queue_count - 1, 0));
		}

		tick_ctx_insert_old_group(sched, ctx, group, full_tick);
		csgs_upd_ctx_queue_reqs(ptdev, &upd_ctx, i,
					csg_iface->output->ack ^ CSG_STATUS_UPDATE,
					CSG_STATUS_UPDATE);
	}

	ret = csgs_upd_ctx_apply_locked(ptdev, &upd_ctx);
	if (ret) {
		panthor_device_schedule_reset(ptdev);
		ctx->csg_upd_failed_mask |= upd_ctx.timedout_mask;
	}
}

static void
tick_ctx_cleanup(struct panthor_scheduler *sched,
		 struct panthor_sched_tick_ctx *ctx)
{
	struct panthor_device *ptdev = sched->ptdev;
	struct panthor_group *group, *tmp;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(ctx->old_groups); i++) {
		list_for_each_entry_safe(group, tmp, &ctx->old_groups[i], run_node) {
			/* If everything went fine, we should only have groups
			 * to be terminated in the old_groups lists.
			 */
			drm_WARN_ON(&ptdev->base, !ctx->csg_upd_failed_mask &&
				    group_can_run(group));

			if (!group_can_run(group)) {
				panthor_group_term(group);
			} else if (group->csg_id >= 0) {
				list_del_init(&group->run_node);
			} else {
				list_move(&group->run_node,
					  panthor_csf_group_is_idle(group) ?
					  &sched->groups.idle[group->priority] :
					  &sched->groups.runnable[group->priority]);
			}
			group_put(group);
		}
	}

	for (i = 0; i < ARRAY_SIZE(ctx->groups); i++) {
		/* If everything went fine, the groups to schedule lists should
		 * be empty.
		 */
		drm_WARN_ON(&ptdev->base,
			    !ctx->csg_upd_failed_mask && !list_empty(&ctx->groups[i]));

		list_for_each_entry_safe(group, tmp, &ctx->groups[i], run_node) {
			if (group->csg_id >= 0) {
				list_del_init(&group->run_node);
			} else {
				list_move(&group->run_node,
					  panthor_csf_group_is_idle(group) ?
					  &sched->groups.idle[group->priority] :
					  &sched->groups.runnable[group->priority]);
			}
			group_put(group);
		}
	}
}

static void
tick_ctx_apply(struct panthor_scheduler *sched, struct panthor_sched_tick_ctx *ctx)
{
	struct panthor_group *group, *tmp;
	struct panthor_device *ptdev = sched->ptdev;
	int prio, new_csg_prio = MAX_CSG_PRIO, i;
	u32 free_csg_slots = 0;
	struct panthor_csg_slots_upd_ctx upd_ctx;
	bool prev_groups_idle = true;
	int ret;

	csgs_upd_ctx_init(&upd_ctx);

	for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1; prio >= 0; prio--) {
		/* Suspend or terminate evicted groups. */
		list_for_each_entry(group, &ctx->old_groups[prio], run_node) {
			bool term = !group_can_run(group);
			int csg_id = group->csg_id;

			if (drm_WARN_ON(&ptdev->base, csg_id < 0))
				continue;

			csgs_upd_ctx_queue_reqs(ptdev, &upd_ctx, csg_id,
						term ? CSG_STATE_TERMINATE : CSG_STATE_SUSPEND,
						CSG_STATE_MASK);
		}

		/* Update priorities on already running groups. */
		list_for_each_entry(group, &ctx->groups[prio], run_node) {
			struct panthor_csf_fw_csg_iface *csg_iface;
			int csg_id = group->csg_id;

			if (csg_id < 0) {
				new_csg_prio--;
				continue;
			}

			csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
			if (sched->csg_slots[csg_id].priority == new_csg_prio) {
				new_csg_prio--;
				continue;
			}

			csg_slot_update_endpoint_req(
				ptdev, csg_id,
				CSG_EP_REQ_PRIORITY(new_csg_prio),
				CSG_EP_REQ_PRIORITY_MASK);

			csgs_upd_ctx_queue_reqs(ptdev, &upd_ctx, csg_id,
						csg_iface->output->ack ^ CSG_ENDPOINT_CONFIG,
						CSG_ENDPOINT_CONFIG);
			new_csg_prio--;
		}
	}

	ret = csgs_upd_ctx_apply_locked(ptdev, &upd_ctx);
	if (ret) {
		panthor_device_schedule_reset(ptdev);
		ctx->csg_upd_failed_mask |= upd_ctx.timedout_mask;
		return;
	}

	/* Unbind evicted groups. */
	for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1; prio >= 0; prio--) {
		list_for_each_entry(group, &ctx->old_groups[prio], run_node) {
			/* This group is gone. Process interrupts to clear
			 * any pending interrupts before we start the new
			 * group.
			 */
			if (group->csg_id >= 0)
				sched_process_csg_irq_locked(ptdev, group->csg_id);

			group_unbind_locked(group);
		}
	}

	for (i = 0; i < sched->csg_slot_count; i++) {
		if (!sched->csg_slots[i].group)
			free_csg_slots |= BIT(i);
	}

	csgs_upd_ctx_init(&upd_ctx);
	new_csg_prio = MAX_CSG_PRIO;

	/* Start new groups. */
	for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1; prio >= 0; prio--) {
		list_for_each_entry(group, &ctx->groups[prio], run_node) {
			int csg_id = group->csg_id;
			struct panthor_csf_fw_csg_iface *csg_iface;
			bool protm_ack = false;

			/* The highest priority non-idle group has pending protected mode queues */
			if (!panthor_csf_group_is_idle(group) && prev_groups_idle) {
				prev_groups_idle = false;

				if (group->protm_queues)
					protm_ack = true;
			}

			if (csg_id >= 0) {
				/* This group is on slot but at least one queue
				 * is waiting for PROTM_ENTER.
				 */
				if (protm_ack)
					csg_slot_prog_locked(ptdev, csg_id,
							     new_csg_prio, protm_ack);

				new_csg_prio--;
				continue;
			}

			csg_id = ffs(free_csg_slots) - 1;
			if (drm_WARN_ON(&ptdev->base, csg_id < 0))
				break;

			csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);
			group_bind_locked(group, csg_id);
			csg_slot_prog_locked(ptdev, csg_id, new_csg_prio--, protm_ack);
			csgs_upd_ctx_queue_reqs(ptdev, &upd_ctx, csg_id,
						group->state == PANTHOR_CS_GROUP_SUSPENDED ?
						CSG_STATE_RESUME : CSG_STATE_START,
						CSG_STATE_MASK);
			csgs_upd_ctx_queue_reqs(ptdev, &upd_ctx, csg_id,
						csg_iface->output->ack ^ CSG_ENDPOINT_CONFIG,
						CSG_ENDPOINT_CONFIG);
			free_csg_slots &= ~BIT(csg_id);
		}
	}

	ret = csgs_upd_ctx_apply_locked(ptdev, &upd_ctx);
	if (ret) {
		panthor_device_schedule_reset(ptdev);
		ctx->csg_upd_failed_mask |= upd_ctx.timedout_mask;
		return;
	}

	for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1; prio >= 0; prio--) {
		list_for_each_entry_safe(group, tmp, &ctx->groups[prio], run_node) {
			list_del_init(&group->run_node);

			/* If the group has been destroyed while we were
			 * scheduling, ask for an immediate tick to
			 * re-evaluate as soon as possible and get rid of
			 * this dangling group.
			 */
			if (group->destroyed)
				ctx->immediate_tick = true;
			group_put(group);
		}

		/* Return evicted groups to the idle or run queues. Groups
		 * that can no longer be run (because they've been destroyed
		 * or experienced an unrecoverable error) will be scheduled
		 * for destruction in tick_ctx_cleanup().
		 */
		list_for_each_entry_safe(group, tmp, &ctx->old_groups[prio], run_node) {
			if (!group_can_run(group))
				continue;

			if (panthor_csf_group_is_idle(group))
				list_move_tail(&group->run_node, &sched->groups.idle[prio]);
			else
				list_move_tail(&group->run_node, &sched->groups.runnable[prio]);
			group_put(group);
		}
	}

	sched->used_csg_slot_count = ctx->group_count;
	sched->might_have_idle_groups = ctx->idle_group_count > 0;

	ret = glb_protm_enter(ptdev);
	if (ret) {
		panthor_device_schedule_reset(ptdev);
		ctx->csg_upd_failed_mask = U32_MAX;
	}
}

static u64
tick_ctx_update_resched_target(struct panthor_scheduler *sched,
			       const struct panthor_sched_tick_ctx *ctx)
{
	/* We had space left, no need to reschedule until some external event happens. */
	if (!tick_ctx_is_full(sched, ctx))
		goto no_tick;

	/* If idle groups were scheduled, no need to wake up until some external
	 * event happens (group unblocked, new job submitted, ...).
	 */
	if (ctx->idle_group_count)
		goto no_tick;

	if (drm_WARN_ON(&sched->ptdev->base, ctx->min_priority >= PANTHOR_CSG_PRIORITY_COUNT))
		goto no_tick;

	/* If there are groups of the same priority waiting, we need to
	 * keep the scheduler ticking, otherwise, we'll just wait for
	 * new groups with higher priority to be queued.
	 */
	if (!list_empty(&sched->groups.runnable[ctx->min_priority])) {
		u64 resched_target = sched->last_tick + sched->tick_period;

		if (time_before64(sched->resched_target, sched->last_tick) ||
		    time_before64(resched_target, sched->resched_target))
			sched->resched_target = resched_target;

		return sched->resched_target - sched->last_tick;
	}

no_tick:
	sched->resched_target = U64_MAX;
	return U64_MAX;
}

/*
 * panthor_csf_scheduler_tick() - Process a scheduler tick.
 * @sched: Scheduler.
 */
void panthor_csf_scheduler_tick(struct panthor_scheduler *sched)
{
	struct panthor_device *ptdev = sched->ptdev;
	struct panthor_sched_tick_ctx ctx;
	u64 remaining_jiffies = 0, resched_delay;
	u64 now = get_jiffies_64();
	int prio, ret, cookie;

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

	if (time_before64(now, sched->resched_target))
		remaining_jiffies = sched->resched_target - now;

	mutex_lock(&sched->lock);
	if (atomic_read(&ptdev->pm.state) != PANTHOR_DEVICE_PM_STATE_ACTIVE)
		goto out_unlock;

	if (panthor_device_reset_is_pending(sched->ptdev))
		goto out_unlock;

	if (panthor_fw_is_hanging(sched->ptdev))
		goto out_unlock;

	tick_ctx_init(sched, &ctx, remaining_jiffies != 0);
	if (ctx.csg_upd_failed_mask)
		goto out_cleanup_ctx;

	if (remaining_jiffies) {
		/* Scheduling forced in the middle of a tick. Only RT groups
		 * can preempt non-RT ones. Currently running RT groups can't be
		 * preempted.
		 */
		for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1;
		     prio >= 0 && !tick_ctx_is_full(sched, &ctx);
		     prio--) {
			tick_ctx_pick_groups_from_list(sched, &ctx, &ctx.old_groups[prio],
						       true, true);
			if (prio == PANTHOR_CSG_PRIORITY_RT) {
				tick_ctx_pick_groups_from_list(sched, &ctx,
							       &sched->groups.runnable[prio],
							       true, false);
			}
		}
	}

	/* First pick non-idle groups */
	for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1;
	     prio >= 0 && !tick_ctx_is_full(sched, &ctx);
	     prio--) {
		tick_ctx_pick_groups_from_list(sched, &ctx, &sched->groups.runnable[prio],
					       true, false);
		tick_ctx_pick_groups_from_list(sched, &ctx, &ctx.old_groups[prio], true, true);
	}

	/* If we have free CSG slots left, pick idle groups */
	for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1;
	     prio >= 0 && !tick_ctx_is_full(sched, &ctx);
	     prio--) {
		/* Check the old_group queue first to avoid reprogramming the slots */
		tick_ctx_pick_groups_from_list(sched, &ctx, &ctx.old_groups[prio], false, true);
		tick_ctx_pick_groups_from_list(sched, &ctx, &sched->groups.idle[prio],
					       false, false);
	}

	tick_ctx_apply(sched, &ctx);
	if (ctx.csg_upd_failed_mask)
		goto out_cleanup_ctx;

	if (ctx.idle_group_count == ctx.group_count) {
		panthor_devfreq_record_idle(sched->ptdev);
		if (sched->pm.has_ref) {
			pm_runtime_put_autosuspend(ptdev->base.dev);
			sched->pm.has_ref = false;
		}
	} else {
		panthor_devfreq_record_busy(sched->ptdev);
		if (!sched->pm.has_ref) {
			pm_runtime_get(ptdev->base.dev);
			sched->pm.has_ref = true;
		}
	}

	sched->last_tick = now;
	resched_delay = tick_ctx_update_resched_target(sched, &ctx);
	if (ctx.immediate_tick)
		resched_delay = 0;

	if (resched_delay != U64_MAX)
		panthor_sched_queue_tick(sched, resched_delay);

out_cleanup_ctx:
	tick_ctx_cleanup(sched, &ctx);

out_unlock:
	mutex_unlock(&sched->lock);
	pm_runtime_mark_last_busy(ptdev->base.dev);
	pm_runtime_put_autosuspend(ptdev->base.dev);

out_dev_exit:
	drm_dev_exit(cookie);
}

/**
 * panthor_csf_sync_upd_work() - Worker for updating sync objects.
 * @work: Pointer to the work struct to be used for the sync updates.
 */
void panthor_csf_sync_upd_work(struct work_struct *work)
{
	struct panthor_scheduler *sched = container_of(work,
						      struct panthor_scheduler,
						      sync_upd_work);
	struct panthor_group *group, *tmp;
	bool immediate_tick = false;

	trace_panthor_device_generic_work_guard(sched->ptdev, "sched", "panthor_csf_sync_upd_work");

	mutex_lock(&sched->lock);
	list_for_each_entry_safe(group, tmp, &sched->groups.waiting, wait_node) {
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

		if (unblocked_queues) {
			group->blocked_queues &= ~unblocked_queues;

			/* Sync updates from XGS queue could happen when we are not ticking */
			if (sched->resched_target == U64_MAX)
				immediate_tick = true;

			if (group->csg_id < 0) {
				list_move(&group->run_node,
					  &sched->groups.runnable[group->priority]);
				if (group->priority == PANTHOR_CSG_PRIORITY_RT)
					immediate_tick = true;
			}
		}

		if (!group->blocked_queues)
			list_del_init(&group->wait_node);
	}
	mutex_unlock(&sched->lock);

	if (immediate_tick)
		panthor_sched_queue_tick(sched, 0);
}

/**
 * panthor_csf_sched_reset_in_progress() - Check if GPU reset is in progress.
 * @sched: Scheduler.
 * @group: Group.
 *
 * Return: true if reset is in progress, false otherwise.
 */
bool panthor_csf_sched_reset_in_progress(struct panthor_scheduler *sched,
	struct panthor_group *group)
{
	return atomic_read(&sched->reset.in_progress);
}

void *panthor_csf_group_alloc_priv_data(void)
{
	return kzalloc(sizeof(struct panthor_group_priv_data), GFP_KERNEL);
}

/**
 * panthor_csf_group_schedule_locked() - Schedule in group, with scheduler lock taken.
 * @group: Group to schedule.
 * @queue_mask: Mask of queues to schedule.
 */
void panthor_csf_group_schedule_locked(struct panthor_group *group, u32 queue_mask)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct list_head *queue = &sched->groups.runnable[group->priority];
	u64 delay_jiffies = 0;
	bool was_idle;
	u64 now;

	lockdep_assert_held(&sched->lock);

	if (!group_can_run(group))
		return;

	/* All updated queues are blocked, no need to wake up the scheduler. */
	if ((queue_mask & group->blocked_queues) == queue_mask)
		return;

	was_idle = panthor_csf_group_is_idle(group);
	group->idle_queues &= ~queue_mask;

	/* Don't mess up with the lists if we're in a middle of a reset. */
	if (panthor_csf_sched_reset_in_progress(sched, group))
		return;

	if (was_idle && !panthor_csf_group_is_idle(group))
		list_move_tail(&group->run_node, queue);

	/* RT groups are preemptive. */
	if (group->priority == PANTHOR_CSG_PRIORITY_RT) {
		panthor_sched_queue_tick(sched, 0);
		return;
	}

	/* Some groups might be idle, force an immediate tick to
	 * re-evaluate.
	 */
	if (sched->might_have_idle_groups) {
		panthor_sched_queue_tick(sched, 0);
		return;
	}

	/* Scheduler is ticking, nothing to do. */
	if (sched->resched_target != U64_MAX) {
		/* If there are free slots, force immediating ticking. */
		if (sched->used_csg_slot_count < sched->csg_slot_count)
			panthor_sched_queue_tick(sched, 0);

		return;
	}

	/* Scheduler tick was off, recalculate the resched_target based on the
	 * last tick event, and queue the scheduler work.
	 */
	now = get_jiffies_64();
	sched->resched_target = sched->last_tick + sched->tick_period;
	if (sched->used_csg_slot_count == sched->csg_slot_count &&
	    time_before64(now, sched->resched_target))
		delay_jiffies = min_t(unsigned long, sched->resched_target - now, ULONG_MAX);

	panthor_sched_queue_tick(sched, delay_jiffies);
}

/**
 * panthor_csf_group_can_start_stop() - Check if group can be started/stopped
 *                                  via panthor_group_start/stop.
 * @group: Group to be checked.
 *
 * Return: true if group can be started/stopped, false otherwise.
 */
bool panthor_csf_group_can_start_stop(struct panthor_group *group)
{
	return true;
}

/**
 * panthor_csf_sched_resume() - Resume scheduler work.
 * @ptdev: Device.
 */
void panthor_csf_sched_resume(struct panthor_device *ptdev)
{}

/**
 * terminate_timedout_csgs() - terminate any groups which have timed out
 * @ptdev: Device.
 * @upd_ctx: Group slots update context.
 *
 */
static void terminate_timedout_csgs(struct panthor_device *ptdev,
					struct panthor_csg_slots_upd_ctx *upd_ctx)
{
	if (upd_ctx->timedout_mask) {
		struct panthor_scheduler *sched = ptdev->scheduler;
		u32 slot_mask = upd_ctx->timedout_mask;

		drm_err(&ptdev->base, "CSG suspend failed, escalating to termination");
		csgs_upd_ctx_init(upd_ctx);
		while (slot_mask) {
			u32 csg_id = ffs(slot_mask) - 1;
			struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];

			/* If the group was still usable before that point, we consider
			 * it innocent.
			 */
			if (group_can_run(csg_slot->group))
				csg_slot->group->innocent = true;

			/* We consider group suspension failures as fatal and flag the
			 * group as unusable.
			 */
			panthor_group_set_timedout(csg_slot->group);

			csgs_upd_ctx_queue_reqs(ptdev, upd_ctx, csg_id,
						CSG_STATE_TERMINATE,
						CSG_STATE_MASK);
			slot_mask &= ~BIT(csg_id);
		}

		csgs_upd_ctx_apply_locked(ptdev, upd_ctx);

		slot_mask = upd_ctx->timedout_mask;
		while (slot_mask) {
			u32 csg_id = ffs(slot_mask) - 1;
			struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];

			/* Terminate command timedout, but the soft-reset will
			 * automatically terminate all active groups, so let's
			 * force the state to halted here.
			 */
			if (csg_slot->group->state != PANTHOR_CS_GROUP_TERMINATED)
				csg_slot->group->state = PANTHOR_CS_GROUP_TERMINATED;
			slot_mask &= ~BIT(csg_id);
		}
	}
}

/**
 * panthor_csf_sched_suspend() - Suspend scheduler work.
 * @ptdev: Device.
 */
int panthor_csf_sched_suspend(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_csg_slots_upd_ctx upd_ctx;
	struct panthor_group *group;
	u32 suspended_slots;
	u32 csg_id;
	int ret = 0;

	guard(mutex)(&sched->lock);

	csgs_upd_ctx_init(&upd_ctx);
	for_each_in_use_csg(csg_id, sched) {
		struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];
		struct panthor_group *group = csg_slot->group;

		if (group) {
			bool term = !group_can_run(group);

			csgs_upd_ctx_queue_reqs(ptdev, &upd_ctx, csg_id,
						term ? CSG_STATE_TERMINATE : CSG_STATE_SUSPEND,
						CSG_STATE_MASK);
		}
	}

	suspended_slots = upd_ctx.update_mask;

	csgs_upd_ctx_apply_locked(ptdev, &upd_ctx);
	suspended_slots &= ~upd_ctx.timedout_mask;
	terminate_timedout_csgs(ptdev, &upd_ctx);

	/* Flush L2 and LSC caches to make sure suspend state is up-to-date.
	 * If the flush fails, flag all queues for termination.
	 */
	if (suspended_slots) {
		bool flush_caches_failed = false;
		u32 slot_mask = suspended_slots;

		if (panthor_gpu_flush_caches(ptdev, CACHE_CLEAN, CACHE_CLEAN, 0))
			flush_caches_failed = true;

		while (slot_mask) {
			csg_id = ffs(slot_mask) - 1;
			struct panthor_csg_slot *csg_slot = &sched->csg_slots[csg_id];

			if (flush_caches_failed)
				csg_slot->group->state = PANTHOR_CS_GROUP_TERMINATED;
			else
				csg_slot_sync_update_locked(ptdev, csg_id);

			slot_mask &= ~BIT(csg_id);
		}
	}

	for_each_in_use_csg(csg_id, sched) {
		group = sched->csg_slots[csg_id].group;

		if (!group)
			continue;

		guard(group_ref)(group);

		if (group->csg_id >= 0) {
			sched_process_csg_irq_locked(ptdev, group->csg_id);

			/* Check if group has become active (from user submit) */
			if (group_can_run(group) && !slot_is_idle(ptdev, group->csg_id))
				ret = -EBUSY;
		}

		group_unbind_locked(group);

		drm_WARN_ON(&group->ptdev->base, !list_empty(&group->run_node));

		if (group_can_run(group)) {
			list_add(&group->run_node,
				 &sched->groups.idle[group->priority]);
		} else {
			/* We don't bother stopping the scheduler if the group is
			 * faulty, the group termination work will finish the job.
			 */
			list_del_init(&group->wait_node);
			group_queue_work(group, term);
		}
	}

	return ret;
}

void panthor_csf_sched_term_pending_csgs(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{}

/**
 * panthor_csf_sched_kick() - Kick group queues.
 * @pfile: Panthor file.
 * @group_handle: Group handle to kick.
 * @queue_mask: Group queues to kick.
 */
void panthor_csf_sched_kick(struct panthor_file *pfile, u32 group_handle, u32 queue_mask)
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

	mutex_lock(&sched->lock);

	if (group->csg_id < 0)
		panthor_csf_group_schedule_locked(group, queue_mask);
	else
		/* All queues share same doorbell page, so we just need to ring one */
		gpu_write(pfile->ptdev, CSF_DOORBELL(group->doorbell_id), 1);

	mutex_unlock(&sched->lock);

	group_put(group);
}

/**
 * panthor_csf_sched_alloc_suspend_buf_mem() - Allocate suspend buffer.
 * @ptdev: Device.
 *
 * Return: A valid pointer in case of success, an ERR_PTR() otherwise.
 */
struct panthor_kernel_bo *
panthor_csf_sched_alloc_suspend_buf_mem(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_csg_iface *csg_iface = panthor_csf_fw_get_csg_iface(ptdev, 0);
	u32 suspend_size = csg_iface->control->suspend_size;

	return panthor_csf_fw_alloc_suspend_buf_mem(ptdev, suspend_size);
}

/**
 * panthor_csf_sched_alloc_protm_suspend_buf_mem() - Allocate protm suspend buffer.
 * @ptdev: Device.
 *
 * Return: A valid pointer in case of success, an ERR_PTR() otherwise.
 */
struct panthor_kernel_bo *
panthor_csf_sched_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev)
{
	struct panthor_csf_fw_csg_iface *csg_iface = panthor_csf_fw_get_csg_iface(ptdev, 0);
	u32 suspend_size = csg_iface->control->protm_suspend_size;

	return panthor_csf_fw_alloc_protm_suspend_buf_mem(ptdev, suspend_size);
}

/**
 * panthor_csf_sched_set_user_mmap_offsets() -
 * @group: Group to set offsets for.
 * @group_args: Arguments object to store offsets in.
 * @gid: Group ID allocated from the per-file group pool.
 */
void panthor_csf_sched_set_user_mmap_offsets(
	struct panthor_group *group,
	struct drm_panthor_group_create *group_args,
	u32 gid)
{
	group_args->user_io_mmap_offset =
		drm_vma_node_offset_addr(&group->user_io_mem->obj->vma_node);
	group_args->doorbell_mmap_offset = PANTHOR_DOORBELL_OFFSET(gid - 1);
#ifdef CONFIG_ARM64
	if (test_tsk_thread_flag(current, TIF_32BIT))
		group_args->doorbell_mmap_offset -=
			(DRM_PANTHOR_USER_MMIO_OFFSET_64BIT -
			 DRM_PANTHOR_USER_MMIO_OFFSET_32BIT);
#endif
}

/**
 * panthor_csf_sched_alloc_csg_user_io_mem()
 * @ptdev: Device.
 *
 * Allocate memory for CSG User IO.
 */
struct panthor_kernel_bo *
panthor_csf_sched_alloc_csg_user_io_mem(struct panthor_device *ptdev)
{
	return panthor_csf_fw_alloc_csg_user_io_mem(ptdev);
}

/**
 * panthor_csf_group_cleanup() - Cleanup group for destruction.
 * @sched: Scheduler.
 * @group: Group to cleanup.
 */
void panthor_csf_group_cleanup(struct panthor_scheduler *sched,
	struct panthor_group *group)
{
	mutex_lock(&sched->reset.lock);
	mutex_lock(&sched->lock);
	group->destroyed = true;
	if (group->csg_id >= 0)
		panthor_sched_queue_tick(sched, 0);
	else if (!panthor_csf_sched_reset_in_progress(sched, group)) {
		/* Remove from the run queues, so the scheduler can't
		 * pick the group on the next tick.
		 */
		panthor_group_term(group);
	}
	mutex_unlock(&sched->lock);
	mutex_unlock(&sched->reset.lock);
}

/**
 * panthor_csf_sched_set_cs_slot_counts() - Set scheduler max slot counts.
 * @sched: Scheduler.
 */
void panthor_csf_sched_set_cs_slot_counts(struct panthor_scheduler *sched)
{
	struct panthor_device *ptdev = sched->ptdev;
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	struct panthor_csf_fw_csg_iface *csg_iface = panthor_csf_fw_get_csg_iface(ptdev, 0);
	struct panthor_csf_fw_cs_iface *cs_iface = panthor_csf_fw_get_cs_iface(ptdev, 0, 0);
	int num_groups;

	/* The highest bit in JOB_INT_* is reserved for global IRQs. That
	 * leaves 31 bits for CSG IRQs, hence the MAX_CSGS clamp here.
	 */
	num_groups = min_t(u32, MAX_CSGS, glb_iface->control->group_num);

	/* The FW-side scheduler might deadlock if two groups with the same
	 * priority try to access a set of resources that overlaps, with part
	 * of the resources being allocated to one group and the other part to
	 * the other group, both groups waiting for the remaining resources to
	 * be allocated. To avoid that, it is recommended to assign each CSG a
	 * different priority. In theory we could allow several groups to have
	 * the same CSG priority if they don't request the same resources, but
	 * that makes the scheduling logic more complicated, so let's clamp
	 * the number of CSG slots to MAX_CSG_PRIO + 1 for now.
	 */
	num_groups = min_t(u32, MAX_CSG_PRIO + 1, num_groups);

	sched->sb_slot_count = CS_FEATURES_SCOREBOARDS(cs_iface->control->features);
	sched->csg_slot_count = num_groups;
	sched->cs_slot_count = csg_iface->control->stream_num;
}

/**
 * panthor_csf_sched_set_csif_info() - Set CS interface information data.
 * @ptdev: Device.
 * @sched: Scheduler.
 */
void panthor_csf_sched_set_csif_info(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);

	ptdev->csif_info.csg_slot_count = sched->csg_slot_count;
	ptdev->csif_info.cs_slot_count = sched->cs_slot_count;
	ptdev->csif_info.scoreboard_slot_count = sched->sb_slot_count;
	ptdev->csif_info.version = glb_iface->control->version;
	ptdev->csif_info.features = glb_iface->control->features;
}

/**
 * panthor_csf_sched_csg_mm_init() - Initialize CSG memory management workers.
 * @ptdev: Device.
 * @sched: Scheduler.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_csf_sched_csg_mm_init(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{
	return 0;
}

/**
 * panthor_csf_sched_check_csg_suspend_and_handle_cs_fault()
 * @ptdev: Device.
 * @csg_suspend_id_bm: Group slot.
 *
 * Check if CSG is suspended and, if not, handle any CS faults.
 *
 * Return: true if CSG is suspended, false otherwise.
 */
bool panthor_csf_sched_check_csg_suspend_and_handle_cs_fault(struct panthor_device *ptdev,
					       u32 csg_suspend_id_bm)
{
	const u32 csg_id = __ffs(csg_suspend_id_bm);
	struct panthor_csf_fw_csg_iface *csg_iface;
	u32 ring_cs_db_mask = 0;
	u32 cs_irq_req, cs_irq_ack, cs_irqs;

	if (drm_WARN_ON(&ptdev->base, csg_id >= ptdev->scheduler->csg_slot_count))
		return false;

	if (drm_WARN_ON(&ptdev->base, !is_power_of_2(csg_suspend_id_bm)))
		return false;

	csg_iface = panthor_csf_fw_get_csg_iface(ptdev, csg_id);

	if ((csg_iface->output->ack & CSG_STATE_MASK) == CSG_STATE_SUSPEND)
		return true;

	cs_irq_req = READ_ONCE(csg_iface->output->cs_irq_req);
	cs_irq_ack = READ_ONCE(csg_iface->input->cs_irq_ack);

	cs_irqs = cs_irq_req ^ cs_irq_ack;
	while (cs_irqs) {
		u32 cs_id = ffs(cs_irqs) - 1;
		struct panthor_csf_fw_cs_iface *cs_iface =
			panthor_csf_fw_get_cs_iface(ptdev, csg_id, cs_id);
		u32 req, ack, fault;

		req = cs_iface->input->req;
		ack = cs_iface->output->ack;
		fault = (req ^ ack) &  CS_FAULT;

		if (fault) {
			cs_slot_process_fault_event_locked(ptdev, csg_id, cs_id);
			panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, cs_iface,
					req, ack, CS_FAULT);
			ring_cs_db_mask |= BIT(cs_id);
		}

		cs_irqs &= ~BIT(cs_id);
	}

	if (ring_cs_db_mask) {
		panthor_fw_toggle_reqs(ptdev->fw_cs_iface_lock, csg_iface,
				doorbell_req, doorbell_ack, ring_cs_db_mask);
		panthor_csf_fw_ring_csg_doorbells(ptdev, BIT(csg_id));
	}

	return false;
}

/**
 * panthor_csf_sched_disconnect_empty_vm_groups()
 * @vm_groups_list: List of VM groups to disconnect.
 * @min_empty_time: Minimum time required for a group to be empty.
 *
 * Stub function, not implemented for legacy firmware.
 *
 * Return: false.
 */
bool panthor_csf_sched_disconnect_empty_vm_groups(struct list_head *vm_groups_list,
	u64 min_empty_time)
{
	return false;
}

/**
 * panthor_csf_sched_is_vm_groups_empty() - Check if the list of VM groups is empty.
 * @vm_groups_list: List of VM groups to check.
 *
 * Stub function, not implemented for legacy firmware.
 *
 * Return: false.
 */
bool panthor_csf_sched_is_vm_groups_empty(struct list_head *vm_groups_list)
{
	return false;
}

/**
 * panthor_csf_sched_handle_glb_user_output_fault()
 * @pfile: Panthor file.
 * @vmf: VM fault.
 *
 * Get the mmap offset for the global user output.
 * Stub implementation, not used for legacy firmware.
 *
 * Return: The VM fault value.
 */
vm_fault_t panthor_csf_sched_handle_glb_user_output_fault(struct panthor_file *pfile,
					       struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

/**
 * panthor_csf_sched_get_glb_user_output_mmap_offset()
 * @pfile: Panthor file.
 *
 * Get the mmap offset for the global user output.
 * Stub implementation, not used for legacy firmware.
 *
 * Return: The mmap offset for the global user output.
 */
unsigned long
panthor_csf_sched_get_glb_user_output_mmap_offset(struct panthor_file *pfile)
{
	return 0;
}

/**
 * panthor_csf_sched_handle_user_io_pages_mapping()
 * @pfile: Panthor file.
 * @vma: Memory area to update for User IO the page mapping.
 *
 * Stub implementation, not used for legacy firmware.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_csf_sched_handle_user_io_pages_mapping(struct panthor_file *pfile,
					       struct vm_area_struct *vma)
{
	return 0;
}

/**
 * panthor_csf_sched_progress_timeout_kcycles_store() - Update the progress timer timeout.
 * @ptdev: Device.
 * @value: Progress timer cycles value in units of 1024 cycles.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_csf_sched_progress_timeout_kcycles_store(struct panthor_device *ptdev, u32 value)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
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
	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack,
							GLB_CFG_PROGRESS_TIMER);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	mutex_unlock(&sched->lock);

	ret = panthor_csf_fw_glb_wait_acks(ptdev, GLB_CFG_PROGRESS_TIMER,
					   &acked, FW_REQ_TIMEOUT_MS);
	if (ret)
		drm_err(&ptdev->base, "Progress timer set timedout");

	drm_dev_exit(cookie);

drm_dev_failed:
	pm_runtime_put_autosuspend(ptdev->base.dev);
	return ret;
}

/**
 * panthor_csf_sched_set_pwroff_timer_us_store() - Update the poweroff timer timeout.
 * @ptdev: Device.
 * @value_us: Poweroff timer value in microseconds.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_csf_sched_set_pwroff_timer_us(struct panthor_device *ptdev, u64 value_us)
{
	struct panthor_csf_fw_global_iface *glb_iface = panthor_csf_fw_get_glb_iface(ptdev);
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 acked;
	int ret = 0;

	glb_iface->pwroff_timer_us = value_us;
	if (pm_runtime_get_if_in_use(ptdev->base.dev) <= 0)
		return ret;

	mutex_lock(&sched->lock);
	glb_iface->input->poweroff_timer = panthor_csf_fw_conv_timeout(ptdev,
							value_us * NSEC_PER_USEC);
	panthor_fw_toggle_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, ack,
							GLB_CFG_POWEROFF_TIMER);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	if (panthor_csf_fw_glb_wait_acks(ptdev, GLB_CFG_POWEROFF_TIMER,
						&acked, FW_REQ_TIMEOUT_MS)) {
		drm_err(&ptdev->base, "Wait for GLB_CFG_POWEROFF_TIMER failed");
		ret = -EIO;
	}

	if (ret)
		panthor_device_schedule_reset(ptdev);

	mutex_unlock(&sched->lock);
	pm_runtime_put_autosuspend(ptdev->base.dev);
	return ret;
}

/**
 * panthor_csf_sched_unplug() - Unplug scheduler from driver.
 * @ptdev: Device.
 */
void panthor_csf_sched_unplug(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	mutex_lock(&sched->lock);

	if (sched->pm.has_ref) {
		pm_runtime_put(ptdev->base.dev);
		sched->pm.has_ref = false;
	}

	mutex_unlock(&sched->lock);
}

void panthor_csf_sched_prepare_for_vm_destruction(struct panthor_device *ptdev)
{
	/* FW can write out internal state, like the heap context, during CSG
	 * suspend. It is therefore important that the scheduler has fully
	 * evicted any pending and related groups before VM destruction can
	 * safely continue. Failure to do so can lead to GPU page faults.
	 * A controlled termination of a Panthor instance involves destroying
	 * the group(s) before the VM. This means any relevant group eviction
	 * has already been initiated by this point, and we just need to
	 * ensure that any pending scheduler tick has been completed.
	 */
	panthor_sched_wait_tick_kthread_idle(ptdev->scheduler);

	/* Wait for the reset work to also complete, which would have been
	 * triggered if there was a timeout for the CSG terminate request.
	 */
	flush_work(&ptdev->reset.work);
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

void panthor_csf_sched_handle_protm_fault(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	u32 csg_id;

	guard(mutex)(&sched->lock);

	if (!sched->protected_mode)
		return;

	if (drm_WARN_ON(&ptdev->base, !sched->active_protm_group))
		return;

	/* Group will be terminated by the device reset */
	panthor_group_set_fatal(sched->active_protm_group,
				GENMASK(sched->active_protm_group->queue_count - 1, 0));

	if (!panthor_fw_pmode_exit_wait_event_timeout(ptdev))
		goto cleanup_protm;

	/**
	 * GPU failed to exit protected mode. Mark all non-protected mode CSGs
	 * as suspended so that they are unaffected by the GPU reset.
	 */

	for_each_in_use_csg(csg_id, sched) {
		struct panthor_group *group = sched->csg_slots[csg_id].group;

		if (!group || group == sched->active_protm_group)
			continue;

		group->state = PANTHOR_CS_GROUP_SUSPENDED;

		group_unbind_locked(group);

		list_move(&group->run_node,
			   panthor_csf_group_is_idle(group) ?
			   &sched->groups.idle[group->priority] :
			   &sched->groups.runnable[group->priority]);
	}

cleanup_protm:
	sched->protected_mode = false;
	sched->active_protm_group = NULL;
}
