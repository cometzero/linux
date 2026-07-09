// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. */

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>
#include <linux/types.h>

#include "panthor_hw.h"
#include "panthor_sched.h"
#include "panthor_syncobj.h"
#include "panthor_sched_common.h"
#include "panthor_trace.h"

const char * const group_state_string[] = {
	[PANTHOR_CS_GROUP_CREATED] = "CREATED",
	[PANTHOR_CS_GROUP_STARTING] = "STARTING",
	[PANTHOR_CS_GROUP_RESUMING] = "RESUMING",
	[PANTHOR_CS_GROUP_ACTIVE] = "ACTIVE",
	[PANTHOR_CS_GROUP_SUSPENDING] = "SUSPENDING",
	[PANTHOR_CS_GROUP_SUSPENDED] = "SUSPENDED",
	[PANTHOR_CS_GROUP_TERMINATING] = "TERMINATING",
	[PANTHOR_CS_GROUP_TERMINATED] = "TERMINATED",
	[PANTHOR_CS_GROUP_UNKNOWN_STATE] = "UNKNOWN",
};

const char *const glb_fatal_status_errors[GLB_FATAL_STATUS_VALUE_COUNT] = {
	[GLB_FATAL_STATUS_VALUE_OK] = "OK",
	[GLB_FATAL_STATUS_VALUE_ASSERT] = "Firmware assert triggered",
	[GLB_FATAL_STATUS_VALUE_UNEXPECTED_EXCEPTION] =
		"Hardware raised an exception firmware did not expect",
	[GLB_FATAL_STATUS_VALUE_HANG] = "Firmware hangs and watchdog timer expired",
	[GLB_FATAL_STATUS_VALUE_POWER_DELEGATION] =
		"Host did not delegate control over the required power domains",
	[GLB_FATAL_STATUS_VALUE_UNEXPECTED_REQUEST] = "Unexpected GLB_REQ request",
	[GLB_FATAL_STATUS_VALUE_CORE_MASK] = "No cores available",
	[GLB_FATAL_STATUS_VALUE_DMAC_FAILURE] = "DMA controller failure",
	[GLB_FATAL_STATUS_VALUE_BOUNDSAN_FAULT] = "Array bounds sanitizer failure",
	[GLB_FATAL_STATUS_VALUE_STACK_PROTECTOR_FAULT] = "Stack protection failure",
};

static void group_release(struct kref *kref)
{
	struct panthor_group *group = container_of(kref,
						   struct panthor_group,
						   refcount);
	struct panthor_device *ptdev = group->ptdev;

	trace_panthor_device_generic_work_guard(ptdev, "sched", "group_release");

	drm_WARN_ON(&ptdev->base, group->csg_id >= 0);
	drm_WARN_ON(&ptdev->base, !list_empty(&group->run_node));
	drm_WARN_ON(&ptdev->base, !list_empty(&group->wait_node));

	queue_work(panthor_cleanup_wq, &group->release_work);
}

/**
 * group_put() - Release refcount to group.
 * @group: Group to release refcount from.
 */
void group_put(struct panthor_group *group)
{
	if (group)
		kref_put(&group->refcount, group_release);
}

/**
 * group_get() - Acquire refcount to group.
 * @group: Group to acquire refcount from.
 *
 * Return: The group whose refcount was increased, otherwise NULL.
 */
struct panthor_group *group_get(struct panthor_group *group)
{
	if (group)
		kref_get(&group->refcount);

	return group;
}

/**
 * group_from_handle() - Get group corresponding to a handle, with refcount.
 * @pool: Group pool to get pointer from.
 * @group_handle: Group handle.
 *
 * Return: The group corresponding to the handle, otherwise NULL.
 */
struct panthor_group *group_from_handle(struct panthor_group_pool *pool,
					unsigned long group_handle)
{
	struct panthor_group *group;

	xa_lock(&pool->xa);
	group = group_get(xa_find(&pool->xa, &group_handle, group_handle, GROUP_REGISTERED));
	xa_unlock(&pool->xa);

	return group;
}

/**
 * group_from_id() - Get a group pointer corresponding to the per-file group
 * pool ID and take a reference on the pointer.
 * @pool: Group pool to get pointer from.
 * @gid: Group ID allocated from the per-file group pool.
 *
 * Return: The group corresponding to the per-file group pool ID, otherwise
 * NULL.
 */
struct panthor_group *group_from_id(struct panthor_group_pool *pool,
				    unsigned long gid)
{
	struct panthor_group *group, *registered_group;

	xa_lock(&pool->id_xa);
	group = group_get(xa_load(&pool->id_xa, gid));
	xa_unlock(&pool->id_xa);

	if (!group || !group->handle)
		goto err_put_group;

	registered_group = group_from_handle(pool, group->handle);
	group_put(registered_group);
	if (likely(registered_group == group))
		return group;

err_put_group:
	group_put(group);
	return NULL;

}

/**
 * panthor_group_set_timedout() - Mark group as timed out.
 * @group: Group to mark.
 */
void panthor_group_set_timedout(struct panthor_group *group)
{
	lockdep_assert_held(&group->ptdev->scheduler->lock);
	group->timedout = true;
	panthor_trace_queue_timedout(group);
	TRACE_PANTHOR_GROUP_STATE(group);
	if (group->eventfd_group_state_ctx)
		eventfd_signal(group->eventfd_group_state_ctx);
}

static void panthor_group_set_vm_fault(struct panthor_group *group, struct panthor_vm_fault *fault)
{
	struct group_fault *grp_fault = &group->fault;

	lockdep_assert_held(&group->ptdev->scheduler->lock);

	group->vm_fault = true;
	grp_fault->valid_address = fault->valid_address;
	grp_fault->exception_type = CS_EXCEPTION_TYPE(fault->status);
	grp_fault->access_type = CS_EXCEPTION_ACCESS_TYPE(fault->status);
	grp_fault->source_id = CS_EXCEPTION_SOURCE_ID(fault->status);
	grp_fault->address = fault->address;

	if (group->eventfd_group_state_ctx)
		eventfd_signal(group->eventfd_group_state_ctx);
}

/**
 * panthor_group_set_fatal() - Mark group queues as fatal.
 * @group: Group to mark.
 * @fatal_mask: Mask of queues to mark as fatal.
 */
void panthor_group_set_fatal(struct panthor_group *group, u32 fatal_mask)
{
	lockdep_assert_held(&group->ptdev->scheduler->lock);

	group->fatal_queues |= fatal_mask;
	TRACE_PANTHOR_GROUP_STATE(group);
	if (group->eventfd_group_state_ctx && !group->vm_fault)
		eventfd_signal(group->eventfd_group_state_ctx);
}

void panthor_group_set_fault(struct panthor_group *group, u32 fault_mask)
{
	lockdep_assert_held(&group->ptdev->scheduler->lock);

	group->fault_queues |= fault_mask;
	TRACE_PANTHOR_GROUP_STATE(group);
	if (group->eventfd_group_state_ctx && !group->vm_fault)
		eventfd_signal(group->eventfd_group_state_ctx);
}

void panthor_sched_report_mmu_fault_for_vm_groups(struct panthor_device *ptdev,
						  struct list_head *vm_groups_list,
						  struct panthor_vm_fault *fault)
{
	struct panthor_group *group;

	if (!ptdev->scheduler)
		return;

	guard(mutex)(&ptdev->scheduler->lock);

	list_for_each_entry(group, vm_groups_list, vm_node)
		panthor_group_set_vm_fault(group, fault);
}

/**
 * csg_slot_sync_update_locked() - Process CSG_SYNC_UPDATE event.
 * @ptdev: Device.
 * @csg_id: Group slot.
 */
void csg_slot_sync_update_locked(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_csg_slot *csg_slot = &ptdev->scheduler->csg_slots[csg_id];
	struct panthor_group *group = csg_slot->group;

	lockdep_assert_held(&ptdev->scheduler->lock);

	if (group && !group->destroyed) {
		/* Rerun XGS jobs immediately, as this can potentially unblock the group */
		panthor_xgs_queue_pool_recheck(group->pfile);

		if (group->eventfd_sync_update_ctx)
			eventfd_signal(group->eventfd_sync_update_ctx);

		if (!group->user_submit)
			group_queue_work(group, sync_upd);

		panthor_sched_sync_update_eval_blocked_groups_locked(group->pfile);
	}
}

/**
 * group_can_run() - Check if group is in runnable state.
 * @group: Group.
 *
 * Return: true if group is in a runnable state, otherwise false.
 */
bool group_can_run(struct panthor_group *group)
{
	return group->state != PANTHOR_CS_GROUP_TERMINATED &&
	       group->state != PANTHOR_CS_GROUP_UNKNOWN_STATE &&
	       !group->destroyed && group->fatal_queues == 0 &&
	       !group->timedout;
}

/**
 * panthor_group_term() - Terminate and remove group from run queues.
 * @group: Group to terminate.
 */
void panthor_group_term(struct panthor_group *group)
{
	lockdep_assert_held(&group->ptdev->scheduler->lock);
	list_del_init(&group->run_node);
	list_del_init(&group->wait_node);
	group_queue_work(group, term);
}

/**
 * panthor_queue_eval_syncwait() - Evaluate sync wait of a group queue.
 * @group: Group.
 * @queue_idx: ID of queue to evaluate sync wait for.
 *
 * Return: 1 if sync wait is complete, 0 if not, or negative error code if
 * sync object creation failed.
 */
int panthor_queue_eval_syncwait(struct panthor_group *group, u8 queue_idx)
{
	struct panthor_queue *queue = group->queues[queue_idx];
	struct panthor_syncobj *syncobj;
	bool result;
	u64 value;

	lockdep_assert_held(&group->ptdev->scheduler->lock);
	if (!queue->syncwait.syncobj) {
		u64 gpu_va;

		if (panthor_hw_has_feature(group->ptdev, PANTHOR_HW_FEATURE_FW_SCHED))
			gpu_va = queue->syncwait.offset;
		else
			gpu_va = queue->syncwait.gpu_va;
		syncobj = panthor_syncobj_create(group->ptdev,
						 group->vm,
						 gpu_va,
						 queue->syncwait.sync64);
		if (IS_ERR(syncobj))
			return PTR_ERR(syncobj);

		queue->syncwait.syncobj = syncobj;
	}

	value = panthor_syncobj_get_value(queue->syncwait.syncobj);

	if (queue->syncwait.gt)
		result = value > queue->syncwait.ref;
	else
		result = value <= queue->syncwait.ref;

	if (result) {
		panthor_syncobj_release(queue->syncwait.syncobj);
		queue->syncwait.syncobj = NULL;
	}

	return result;
}

void panthor_trace_queue_timedout(struct panthor_group *group)
{
	if (!trace_panthor_vm_queue_timedout_enabled())
		return;

	if (group->csg_id < 0)
		return;

	for (u32 i = 0; i < group->queue_count; i++) {
		struct panthor_queue *queue = group->queues[i];
		const struct panthor_fw_cs_output_iface *cs_kernel_out_blk;
		u64 instr, instr_offset;
		const u64 *instrbuf;
		struct panthor_gem_object *bo;
		struct iosys_map map;

		if (!queue)
			continue;

		cs_kernel_out_blk = panthor_fw_get_cs_iface_output(group->ptdev, group->csg_id, i);
		if (!cs_kernel_out_blk)
			continue;

		bo = panthor_vm_get_bo_for_va(group->vm, cs_kernel_out_blk->status_cmd_ptr,
					      &instr_offset);
		if (IS_ERR(bo))
			continue;

		if (drm_gem_vmap(&bo->base, &map)) {
			drm_gem_object_put(&bo->base);
			continue;
		}

		instrbuf = map.vaddr;
		instr = instrbuf[instr_offset / sizeof(u64)];

		drm_gem_vunmap(&bo->base, &map);
		drm_gem_object_put(&bo->base);

		trace_panthor_vm_queue_timedout(group->ptdev, group->vm, group, queue,
						instr);
	}
}

struct panthor_queue_event *
panthor_queue_create_event(unsigned long event_type, u32 group_handle,
			   u32 cs_id, u32 exception, u64 info, u32 trace_id0, u32 trace_id1,
			   u32 trace_task)
{
	struct panthor_queue_event *__free(kfree) event = NULL;

	event = kzalloc(sizeof(*event), GFP_KERNEL);
	if (!event)
		return ERR_PTR(-ENOMEM);

	event->event = (struct drm_panthor_queue_event){
		.group_handle = group_handle,
		.queue_id = cs_id,
		.event_type = event_type,
		.exception_type = CS_EXCEPTION_TYPE(exception),
		.exception_data = CS_EXCEPTION_DATA(exception),
		.info = info,
		.trace_id0 = trace_id0,
		.trace_id1 = trace_id1,
		.trace_task = trace_task,
	};
	INIT_LIST_HEAD(&event->link);

	return_ptr(event);
}
