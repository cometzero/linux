// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/kthread.h>
#include <linux/limits.h>
#include <linux/pm_runtime.h>
#include <linux/rcupdate.h>
#include <linux/timer.h>
#include <linux/types.h>

#include "panthor_devfreq.h"
#include "panthor_device.h"
#include "panthor_gem.h"
#include "panthor_hw.h"
#include "panthor_mmu.h"
#include "panthor_props.h"
#include "panthor_regs.h"
#include "panthor_sched.h"
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
#include "csf/panthor_sched.h"
#else
#include "am/panthor_sched.h"
#endif
#include "panthor_sched_common.h"
#include "panthor_syncobj.h"
#include "panthor_trace.h"

#define NUM_INSTRS_PER_CACHE_LINE               (64 / sizeof(u64))
#define MAX_INSTRS_PER_JOB                      24

#define GPU_QUEUE_BUFFER_PADDING        512

/*
 * Drain more than one pending group-pool SYNC update per kthread iteration to
 * reduce scheduling overhead, but keep the drain bounded so userspace cannot
 * monopolize the scheduler kthread by continuously queueing updates.
 */
#define PANTHOR_GROUP_POOL_SYNC_UPD_DRAIN_LIMIT 64

/*
 * Tiler OOM handling may allocate memory, so keep each scheduler-kthread pass
 * bounded to avoid delaying unrelated scheduler work behind a burst of OOMs.
 * The number of tiler OOM events to handle at once was chosen based on a
 * typical number of queue groups per process (1) times the maximum number of
 * active processes (4) at any one point.
 */
#define PANTHOR_GROUP_TILER_OOM_DRAIN_LIMIT 4

#ifdef CONFIG_DRM_PANTHOR_SCHED_TICK_PERIOD_MS
#define SCHED_TICK_PERIOD_MS CONFIG_DRM_PANTHOR_SCHED_TICK_PERIOD_MS
#else
#define SCHED_TICK_PERIOD_MS 10
#endif

static void
group_schedule_locked(struct panthor_group *group, u32 queue_mask)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_group_schedule_locked(group, queue_mask);
#else
	panthor_am_group_schedule_locked(group, queue_mask);
#endif
}

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
static void group_tiler_oom_work(struct work_struct *work)
{
	panthor_csf_group_tiler_oom_work(work);
}
#endif

static struct panthor_kernel_bo *
panthor_sched_alloc_suspend_buf_mem(struct panthor_device *ptdev)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_alloc_suspend_buf_mem(ptdev);
#else
	return panthor_am_sched_alloc_suspend_buf_mem(ptdev);
#endif
}

static struct panthor_kernel_bo *
panthor_sched_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_alloc_protm_suspend_buf_mem(ptdev);
#else
	return panthor_am_sched_alloc_protm_suspend_buf_mem(ptdev);
#endif
}

static void
panthor_sched_set_user_mmap_offsets(struct panthor_group *group,
	struct drm_panthor_group_create *group_args,
	u32 gid)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_set_user_mmap_offsets(group, group_args, gid);
#else
	panthor_am_sched_set_user_mmap_offsets(group, group_args, gid);
#endif
}

static struct panthor_kernel_bo *
panthor_sched_alloc_csg_user_io_mem(struct panthor_device *ptdev)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_alloc_csg_user_io_mem(ptdev);
#else
	return panthor_am_sched_alloc_csg_user_io_mem(ptdev);
#endif
}

static struct panthor_kernel_bo *
panthor_sched_alloc_csg_iface_mem(struct panthor_device *ptdev)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return NULL;
#else
	return panthor_am_sched_alloc_csg_iface_mem(ptdev);
#endif
}

static bool
panthor_sched_reset_in_progress(struct panthor_scheduler *sched,
	struct panthor_group *group)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_reset_in_progress(sched, group);
#else
	return panthor_am_sched_reset_in_progress(sched, group);
#endif
}

static void *group_alloc_priv_data(void)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_group_alloc_priv_data();
#else
	return panthor_am_group_alloc_priv_data();
#endif
}

static void panthor_group_cleanup(struct panthor_scheduler *sched,
	struct panthor_group *group)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_group_cleanup(sched, group);
#else
	panthor_am_group_cleanup(sched, group);
#endif
}

static void
sched_process_csg_events(struct panthor_device *ptdev, u32 events)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_process_csg_events(ptdev, events);
#else
	panthor_am_sched_process_csg_events(ptdev, events);
#endif
}

static void panthor_sched_queue_kthread_work(struct panthor_scheduler *sched,
						     u32 work)
{
	if (!atomic_fetch_or(work, &sched->pending_kthread_work))
		complete(&sched->kthread_signal);
}

static void panthor_sched_process_tick(struct panthor_scheduler *sched)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_scheduler_tick(sched);
#else
	panthor_am_scheduler_tick(sched);
#endif
}

static void panthor_sched_tick_timer(struct timer_list *timer)
{
	struct panthor_scheduler *sched = timer_container_of(sched, timer, tick_timer);
	unsigned long flags;

	spin_lock_irqsave(&sched->interrupt_lock, flags);
	if (!sched->tick_disable_count)
		panthor_sched_queue_kthread_work(sched, PANTHOR_SCHED_WORK_TICK);
	spin_unlock_irqrestore(&sched->interrupt_lock, flags);
}

static void
panthor_sched_start_tick_timer_locked(struct panthor_scheduler *sched,
				      unsigned long delay)
{
	lockdep_assert_held(&sched->interrupt_lock);
	mod_timer(&sched->tick_timer, jiffies + delay);
}

static void
panthor_sched_set_cs_slot_counts(struct panthor_scheduler *sched)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_set_cs_slot_counts(sched);
#else
	panthor_am_sched_set_cs_slot_counts(sched);
#endif
}

static void panthor_sched_set_csif_info(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_set_csif_info(ptdev, sched);
#else
	return panthor_am_sched_set_csif_info(ptdev, sched);
#endif
}

static int panthor_sched_csg_mm_init(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_csg_mm_init(ptdev, sched);
#else
	return panthor_am_sched_csg_mm_init(ptdev, sched);
#endif
}

static void panthor_sched_term_pending_csgs(struct panthor_device *ptdev,
	struct panthor_scheduler *sched)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_term_pending_csgs(ptdev, sched);
#else
	panthor_am_sched_term_pending_csgs(ptdev, sched);
#endif
}

void panthor_sched_mark_grps_in_vm_timedout(struct panthor_vm *vm)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_mark_grps_in_vm_timedout(vm);
#else
	panthor_am_sched_mark_grps_in_vm_timedout(vm);
#endif
}

void panthor_sched_send_sample_sync_blk_cnt(struct list_head *vm_groups_list)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_am_sched_send_sample_sync_blk_cnt(vm_groups_list);
#endif
}

void panthor_sched_handle_db_mirror_irq(struct panthor_device *ptdev)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_am_sched_handle_db_mirror_irq(ptdev);
#endif
}

void panthor_sched_handle_yield_irq(struct panthor_device *ptdev, u32 status)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_am_sched_handle_yield_irq(ptdev, status);
#endif
}

/**
 * panthor_sched_progress_timeout_kcycles_store() - Update the progress timer timeout.
 * @ptdev: Device.
 * @value: Progress timer cycles value in units of 1024 cycles.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_sched_progress_timeout_kcycles_store(struct panthor_device *ptdev, u32 value)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_progress_timeout_kcycles_store(ptdev, value);
#else
	return panthor_am_sched_progress_timeout_kcycles_store(ptdev, value);
#endif
}

/**
 * panthor_sched_set_pwroff_timer_us() - Update the poweroff timer timeout.
 * @ptdev: Device.
 * @value: Poweroff timer value in microseconds.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_sched_set_pwroff_timer_us(struct panthor_device *ptdev, u64 value)
{
	int cookie;
	int ret = 0;

	/*
	 * Reject a poweroff timeout value of 0.
	 * Programming it with value 0, disables the power off timer.
	 */
	if (!value) {
		drm_err(&ptdev->base, "Invalid pwroff_timer_us value: 0");
		return -EINVAL;
	}

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return -EBUSY;

	scoped_guard(mutex, &ptdev->pm.state_lock) {
		if (ptdev->always_on) {
			drm_err(&ptdev->base, "Device is always on, pwroff_timer_us has no effect");
			ret = -EINVAL;
			goto out_unlock;
		}
	}

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	ret = panthor_am_sched_set_pwroff_timer_us(ptdev, value);
#else
	ret = panthor_csf_sched_set_pwroff_timer_us(ptdev, value);
#endif

out_unlock:
	drm_dev_exit(cookie);

	return ret;
}

static void queue_start(struct panthor_queue *queue)
{
	struct panthor_job *job;

	/* Re-assign the parent fences. */
	list_for_each_entry(job, &queue->scheduler.pending_list, base.list)
		job->base.s_fence->parent = dma_fence_get(job->done_fence);

	drm_sched_start(&queue->scheduler, 0);
}

static bool panthor_group_can_start_stop(struct panthor_group *group)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_group_can_start_stop(group);
#else
	return panthor_am_group_can_start_stop(group);
#endif
}

static bool group_is_idle(struct panthor_group *group)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_group_is_idle(group);
#else
	return panthor_am_group_is_idle(group);
#endif
}

/**
 * panthor_group_start() - Start runnable group.
 * @group: Group to start.
 */
static void panthor_group_start(struct panthor_group *group)
{
	struct panthor_scheduler *sched = group->ptdev->scheduler;

	lockdep_assert_held(&group->ptdev->scheduler->reset.lock);
	lockdep_assert_held(&group->ptdev->scheduler->lock);

	if (!panthor_group_can_start_stop(group))
		return;

	for (u32 i = 0; i < group->queue_count; i++)
		queue_start(group->queues[i]);

	if (group_can_run(group)) {
		list_move_tail(&group->run_node,
			       group_is_idle(group) ?
			       &sched->groups.idle[group->priority] :
			       &sched->groups.runnable[group->priority]);
	} else {
		panthor_group_term(group);
	}

	group_put(group);
}

void panthor_sched_post_reset(struct panthor_device *ptdev, bool reset_failed)
{
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group, *group_tmp;

	mutex_lock(&sched->reset.lock);
	mutex_lock(&sched->lock);

	list_for_each_entry_safe(group, group_tmp, &sched->reset.stopped_groups, run_node) {
		/* Consider all previously running group as terminated if the
		 * reset failed.
		 */
		if (reset_failed)
			group->state = PANTHOR_CS_GROUP_TERMINATED;

		panthor_group_start(group);
	}

	panthor_sched_term_pending_csgs(ptdev, sched);
	mutex_unlock(&sched->lock);

	/* We're done resetting the GPU, clear the reset.in_progress bit so we can
	 * kick the scheduler.
	 */
	atomic_set(&sched->reset.in_progress, false);
	mutex_unlock(&sched->reset.lock);

	/* No need to queue a tick and update syncs if the reset failed. */
	if (!reset_failed) {
		panthor_sched_queue_tick(sched, 0);
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
		sched_queue_work(sched, sync_upd);
#endif
	}
}

int panthor_sched_suspend(struct panthor_device *ptdev)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_suspend(ptdev);
#else
	return panthor_am_sched_suspend(ptdev);
#endif
}

void panthor_sched_resume(struct panthor_device *ptdev)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_resume(ptdev);
#else
	panthor_am_sched_resume(ptdev);
#endif

	/* Force a tick to re-evaluate after a resume. */
	panthor_sched_immediate_tick(ptdev);
}

void panthor_sched_kick(struct panthor_file *pfile, u32 group_handle, u32 queue_mask)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_kick(pfile, group_handle, queue_mask);
#else
	panthor_am_sched_kick(pfile, group_handle, queue_mask);
#endif
}

bool panthor_sched_check_csg_suspend_and_handle_cs_fault(struct panthor_device *ptdev,
						u32 csg_suspend_id_bm)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_check_csg_suspend_and_handle_cs_fault(ptdev, csg_suspend_id_bm);
#else
	return panthor_am_sched_check_csg_suspend_and_handle_cs_fault(ptdev, csg_suspend_id_bm);
#endif
}

int panthor_sched_handle_user_io_pages_mapping(struct panthor_file *pfile,
					       struct vm_area_struct *vma)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_handle_user_io_pages_mapping(pfile, vma);
#else
	return panthor_am_sched_handle_user_io_pages_mapping(pfile, vma);
#endif
}

vm_fault_t panthor_sched_handle_glb_user_output_fault(struct panthor_file *pfile,
					       struct vm_fault *vmf)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_handle_glb_user_output_fault(pfile, vmf);
#else
	return panthor_am_sched_handle_glb_user_output_fault(pfile, vmf);
#endif
}

unsigned long panthor_sched_get_glb_user_output_mmap_offset(struct panthor_file *pfile)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_get_glb_user_output_mmap_offset(pfile);
#else
	return panthor_am_sched_get_glb_user_output_mmap_offset(pfile);
#endif
}

bool panthor_sched_is_vm_groups_empty(struct list_head *vm_groups_list)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_is_vm_groups_empty(vm_groups_list);
#else
	return panthor_am_sched_is_vm_groups_empty(vm_groups_list);
#endif
}

bool panthor_sched_disconnect_empty_vm_groups(struct list_head *vm_groups_list,
					      u64 min_empty_time)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_csf_sched_disconnect_empty_vm_groups(vm_groups_list,
			min_empty_time);
#else
	return panthor_am_sched_disconnect_empty_vm_groups(vm_groups_list,
			min_empty_time);
#endif
}

static void group_free_queue(struct panthor_group *group, struct panthor_queue *queue)
{
	if (IS_ERR_OR_NULL(queue))
		return;

	if (queue->entity.fence_context)
		drm_sched_entity_destroy(&queue->entity);

	if (queue->scheduler.ops)
		drm_sched_fini(&queue->scheduler);

	panthor_syncobj_release(queue->syncwait.syncobj);

	panthor_kernel_bo_destroy(queue->tracebuf);
	panthor_kernel_bo_destroy(queue->ringbuf);
	panthor_kernel_bo_destroy(queue->profiling.slots);

	/* Release the last_fence we were holding, if any. */
	dma_fence_put(queue->fence_ctx.last_fence);

	kfree_rcu(queue, rcu);
}

static void group_release_work(struct work_struct *work)
{
	struct panthor_group *group = container_of(work,
						   struct panthor_group,
						   release_work);
	u32 i;

	trace_panthor_device_generic_work_guard(group->ptdev, "sched", "group_release_work");

	for (i = 0; i < group->queue_count; i++)
		group_free_queue(group, group->queues[i]);

	panthor_kernel_bo_destroy(group->suspend_buf);
	panthor_kernel_bo_destroy(group->protm_suspend_buf);
	panthor_kernel_bo_destroy(group->user_io_mem);
	panthor_kernel_bo_destroy(group->csg_iface_mem);
	panthor_kernel_bo_destroy(group->syncobjs);
	panthor_kernel_bo_destroy(group->trace_index_buffer);

	panthor_vm_put(group->vm);

	if (group->eventfd_sync_update_ctx)
		eventfd_ctx_put(group->eventfd_sync_update_ctx);

	if (group->eventfd_group_state_ctx)
		eventfd_ctx_put(group->eventfd_group_state_ctx);

	kfree(group->priv);

	kfree(group);
}

/**
 * panthor_sched_report_fw_events() - Report FW events to the scheduler.
 * @ptdev: Pointer to panthor device.
 * @events: Events to report.
 */
void panthor_sched_report_fw_events(struct panthor_device *ptdev, u32 events)
{
	struct panthor_scheduler *sched = READ_ONCE(ptdev->scheduler);

	if (!sched)
		return;

	atomic_fetch_or(events, &sched->fw_events);
	panthor_sched_queue_kthread_work(sched, PANTHOR_SCHED_WORK_FW_EVENTS);
}

/**
 * panthor_sched_cancel_fw_events_work - Cancel pending FW event handling.
 * @ptdev: Pointer to panthor device
 *
 * Clear any pending FW event flags, and serialize with FW event handling so
 * the function returns only after any in-flight FW event processing is done.
 */
void panthor_sched_cancel_fw_events_work(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = READ_ONCE(ptdev->scheduler);

	if (!sched)
		return;

	lockdep_assert_not_held(&sched->lock);

	guard(mutex)(&sched->lock);
	atomic_fetch_andnot(PANTHOR_SCHED_WORK_FW_EVENTS,
			    &sched->pending_kthread_work);
	atomic_set(&sched->fw_events, 0);
}

static bool panthor_sched_tick_kthread_idle(struct panthor_scheduler *sched)
{
	return !(atomic_read(&sched->pending_kthread_work) & PANTHOR_SCHED_WORK_TICK) &&
	       !atomic_read(&sched->kthread_active);
}

void panthor_sched_wait_tick_kthread_idle(struct panthor_scheduler *sched)
{
	wait_event(sched->sched_waitqueue,
		   panthor_sched_tick_kthread_idle(sched));
}

static void panthor_sched_enable_tick_work(struct panthor_scheduler *sched)
{
	guard(spinlock_irqsave)(&sched->interrupt_lock);

	if (WARN_ON_ONCE(!sched->tick_disable_count))
		return;

	sched->tick_disable_count--;
}

/**
 * panthor_sched_queue_tick() - Queue a scheduler tick.
 * @sched: Scheduler.
 * @delay: Delay in jiffies, if set to 0 then we'd cancel any pending timer
 *         and queue the work item to the scheduler kthread directly. If set to
 *         non-0 and there's a pending timer already then the timeout would be
 *         reset to the new value.
 */
void panthor_sched_queue_tick(struct panthor_scheduler *sched, unsigned long delay)
{
	guard(spinlock_irqsave)(&sched->interrupt_lock);

	if (sched->tick_disable_count)
		return;

	if (!delay) {
		panthor_sched_queue_kthread_work(sched, PANTHOR_SCHED_WORK_TICK);
		timer_delete(&sched->tick_timer);
	} else {
		panthor_sched_start_tick_timer_locked(sched, delay);
	}
}

static void panthor_sched_disable_and_drain_tick_work(struct panthor_scheduler *sched)
{
	scoped_guard(spinlock_irqsave, &sched->interrupt_lock) {
		if (!WARN_ON_ONCE(sched->tick_disable_count == U32_MAX))
			sched->tick_disable_count++;
	}

	timer_delete_sync(&sched->tick_timer);

	atomic_fetch_andnot(PANTHOR_SCHED_WORK_TICK,
			    &sched->pending_kthread_work);
	panthor_sched_wait_tick_kthread_idle(sched);
}

/**
 * panthor_sched_cancel_tick_work() - Cancel pending scheduler tick work.
 * @sched: Scheduler.
 *
 * Cancel the tick timer if it has not started yet, and clear any pending
 * scheduler-kthread tick request that may have been queued already. This
 * helper does not wait for an already running timer callback or tick to finish.
 */
void panthor_sched_cancel_tick_work(struct panthor_scheduler *sched)
{
	timer_delete(&sched->tick_timer);
	atomic_fetch_andnot(PANTHOR_SCHED_WORK_TICK,
			    &sched->pending_kthread_work);
}

/**
 * panthor_sched_cancel_tick_work_sync() - Cancel scheduler tick work synchronously.
 * @sched: Scheduler.
 *
 * Cancel the tick timer, clear any pending scheduler-kthread tick request, and
 * wait for in-flight scheduler-kthread work to finish.
 */
void panthor_sched_cancel_tick_work_sync(struct panthor_scheduler *sched)
{
	panthor_sched_disable_and_drain_tick_work(sched);
	panthor_sched_enable_tick_work(sched);
}

/**
 * panthor_sched_doorbell_id() - Get the doorbell ID for a given group.
 * @pfile: Panthor file.
 * @gid: Group ID allocated from the per-file group pool.
 *
 * Return: a doorbell ID if valid, -1 otherwise
 */
u8 panthor_sched_doorbell_id(struct panthor_file *pfile, u32 gid)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	u8 doorbell_id;
	struct panthor_group *group;

	group = group_from_id(gpool, gid);
	if (!group)
		return -1;

	if (!group->queue_count) {
		doorbell_id = -1;
		goto err_put_group;
	}

	mutex_lock(&sched->lock);
	mutex_lock(&ptdev->pm.mmio_lock);

	/* In current implementation, all queues of same group share same doorbell page. */
	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PWR_CONTROL))
		doorbell_id = ptdev->pm.mmio_access_allowed ? group->doorbell_id : -1;
	else
		doorbell_id = group->doorbell_id;

	mutex_unlock(&ptdev->pm.mmio_lock);
	mutex_unlock(&sched->lock);

err_put_group:
	group_put(group);
	return doorbell_id;
}

static struct drm_sched_job *panthor_job_get(struct drm_sched_job *sched_job)
{
	if (sched_job) {
		struct panthor_job *job = container_of(sched_job, struct panthor_job, base);

		kref_get(&job->refcount);
	}

	return sched_job;
}

static void job_release(struct kref *ref)
{
	struct panthor_job *job = container_of(ref, struct panthor_job, refcount);

	drm_WARN_ON(&job->group->ptdev->base, !list_empty(&job->node));

	if (job->base.s_fence)
		drm_sched_job_cleanup(&job->base);

	if (job->done_fence && job->done_fence->ops)
		dma_fence_put(job->done_fence);
	else
		dma_fence_free(job->done_fence);

	group_put(job->group);

	kfree(job);
}

/**
 * panthor_job_put() - Release refcount from job.
 * @sched_job: Job to release refcount from.
 */
void panthor_job_put(struct drm_sched_job *sched_job)
{
	struct panthor_job *job = container_of(sched_job, struct panthor_job, base);

	if (sched_job)
		kref_put(&job->refcount, job_release);
}

static void queue_stop(struct panthor_queue *queue, struct panthor_job *bad_job)
{
	drm_sched_stop(&queue->scheduler, bad_job ? &bad_job->base : NULL);
}

static void panthor_group_stop(struct panthor_group *group)
{
	struct panthor_scheduler *sched = group->ptdev->scheduler;

	lockdep_assert_held(&sched->reset.lock);
	lockdep_assert_held(&sched->lock);

	if (!panthor_group_can_start_stop(group))
		return;

	for (u32 i = 0; i < group->queue_count; i++)
		queue_stop(group->queues[i], NULL);

	group_get(group);
	list_move_tail(&group->run_node, &sched->reset.stopped_groups);
}

static void group_term_post_processing(struct panthor_group *group)
{
	struct panthor_job *job, *tmp;
	LIST_HEAD(faulty_jobs);
	bool cookie;
	u32 i = 0;

	trace_panthor_device_generic_work_guard(group->ptdev, "sched",
						"group_term_post_processing");

	if (drm_WARN_ON(&group->ptdev->base, group_can_run(group)))
		return;

	cookie = dma_fence_begin_signalling();
	for (i = 0; i < group->queue_count; i++) {
		struct panthor_queue *queue = group->queues[i];
		int err;

		if (group->fatal_queues & BIT(i))
			err = -EINVAL;
		else if (group->timedout)
			err = -ETIMEDOUT;
		else
			err = -ECANCELED;

		if (!queue)
			continue;

		spin_lock(&queue->fence_ctx.lock);
		list_for_each_entry_safe(job, tmp, &queue->fence_ctx.in_flight_jobs, node) {
			list_move_tail(&job->node, &faulty_jobs);
			dma_fence_set_error(job->done_fence, err);
			dma_fence_signal_locked(job->done_fence);
		}
		spin_unlock(&queue->fence_ctx.lock);

		if (!group->user_submit)
			/* Manually update the syncobj seqno to unblock waiters. */
			panthor_syncobj_ptr64_signal_with_error(
				group->syncobjs->kmap + (i * PANTHOR_SYNCOBJ64_SIZE),
				atomic64_read(&queue->fence_ctx.seqno),
				~0);
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
		sched_queue_work(group->ptdev->scheduler, sync_upd);
#endif
	}
	dma_fence_end_signalling(cookie);

	list_for_each_entry_safe(job, tmp, &faulty_jobs, node) {
		list_del_init(&job->node);
		panthor_job_put(&job->base);
	}
}

static void group_term_work(struct work_struct *work)
{
	struct panthor_group *group =
		container_of(work, struct panthor_group, term_work);

	trace_panthor_device_generic_work_guard(group->ptdev, "sched", "group_term_work");

	group_term_post_processing(group);
	group_put(group);
}

struct panthor_job_ringbuf_instrs {
	u64 buffer[MAX_INSTRS_PER_JOB];
	u32 count;
};

struct panthor_job_cs_params {
	u32 profile_mask;
	u64 addr_reg; u64 val_reg;
	u64 cycle_reg; u64 time_reg;
	u64 sync_addr; u64 times_addr;
	u64 cs_start; u64 cs_size;
	u32 last_flush; u32 waitall_mask;
};

static void copy_instrs_to_ringbuf(struct panthor_queue *queue,
		       struct panthor_job *job,
		       struct panthor_job_ringbuf_instrs *instrs)
{
	u64 ringbuf_size = queue->ringbuf_size;
	u64 start = job->ringbuf.start & (ringbuf_size - 1);
	u64 size, written;

	/*
	 * We need to write a whole slot, including any trailing zeroes
	 * that may come at the end of it. Also, because instrs.buffer has
	 * been zero-initialised, there's no need to pad it with 0's
	 */
	instrs->count = ALIGN(instrs->count, NUM_INSTRS_PER_CACHE_LINE);
	size = instrs->count * sizeof(u64);
	WARN_ON(size > ringbuf_size);
	written = min(ringbuf_size - start, size);

	memcpy(queue->ringbuf->kmap + start, instrs->buffer, written);

	if (written < size)
		memcpy(queue->ringbuf->kmap,
		       &instrs->buffer[written / sizeof(u64)],
		       size - written);
}

struct panthor_job_profiling_data {
	struct {
		u64 before;
		u64 after;
	} cycles;

	struct {
		u64 before;
		u64 after;
	} time;
};

static void get_job_cs_params(struct panthor_job *job, struct panthor_job_cs_params *params)
{
	struct panthor_group *group = job->group;
	struct panthor_queue *queue = group->queues[job->queue_idx];
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;

	params->addr_reg = ptdev->csif_info.cs_reg_count -
			   ptdev->csif_info.unpreserved_cs_reg_count;
	params->val_reg = params->addr_reg + 2;
	params->cycle_reg = params->addr_reg;
	params->time_reg = params->val_reg;
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	params->sync_addr = panthor_kernel_bo_sync_offset(group->syncobjs) +
			    job->queue_idx * PANTHOR_SYNCOBJ64_SIZE;
#else
	params->sync_addr = panthor_kernel_bo_gpuva(group->syncobjs) +
			    job->queue_idx * PANTHOR_SYNCOBJ64_SIZE;
#endif
	params->times_addr = panthor_kernel_bo_gpuva(queue->profiling.slots) +
			     (job->profiling.slot * sizeof(struct panthor_job_profiling_data));
	params->waitall_mask = GENMASK(sched->sb_slot_count - 1, 0);

	params->cs_start = job->call_info.start;
	params->cs_size = job->call_info.size;
	params->last_flush = job->call_info.latest_flush;

	params->profile_mask = job->profiling.mask;
}

#define JOB_INSTR(__prof, __instr) \
	{ \
		.profile_mask = __prof, \
		.instr = __instr, \
	}

#define JOB_INSTR_ALWAYS(instr) \
	JOB_INSTR(PANTHOR_DEVICE_PROFILING_DISABLED, (instr))
#define JOB_INSTR_TIMESTAMP(instr) \
	JOB_INSTR(PANTHOR_DEVICE_PROFILING_TIMESTAMP, (instr))
#define JOB_INSTR_CYCLES(instr) \
	JOB_INSTR(PANTHOR_DEVICE_PROFILING_CYCLES, (instr))

struct panthor_job_instr {
	u32 profile_mask;
	u64 instr;
};

static void prepare_job_instrs(const struct panthor_job_cs_params *params,
		   struct panthor_job_ringbuf_instrs *instrs)
{
	const struct panthor_job_instr instr_seq[] = {
		/* MOV32 rX+2, cs.latest_flush */
		JOB_INSTR_ALWAYS((2ull << 56) | (params->val_reg << 48) | params->last_flush),
		/* FLUSH_CACHE2.clean_inv_all.no_wait.signal(0) rX+2 */
		JOB_INSTR_ALWAYS((36ull << 56) | (0ull << 48) | (params->val_reg << 40) |
				 (0 << 16) | 0x233),
		/* MOV48 rX:rX+1, cycles_offset */
		JOB_INSTR_CYCLES((1ull << 56) | (params->cycle_reg << 48) |
				 (params->times_addr +
				  offsetof(struct panthor_job_profiling_data, cycles.before))),
		/* STORE_STATE cycles */
		JOB_INSTR_CYCLES((40ull << 56) | (params->cycle_reg << 40) | (1ll << 32)),
		/* MOV48 rX:rX+1, time_offset */
		JOB_INSTR_TIMESTAMP((1ull << 56) | (params->time_reg << 48) |
				    (params->times_addr +
				     offsetof(struct panthor_job_profiling_data, time.before))),
		/* STORE_STATE timer */
		JOB_INSTR_TIMESTAMP((40ull << 56) | (params->time_reg << 40) | (0ll << 32)),
		/* MOV48 rX:rX+1, cs.start */
		JOB_INSTR_ALWAYS((1ull << 56) | (params->addr_reg << 48) | params->cs_start),
		/* MOV32 rX+2, cs.size */
		JOB_INSTR_ALWAYS((2ull << 56) | (params->val_reg << 48) | params->cs_size),
		/* WAIT(0) => waits for FLUSH_CACHE2 instruction */
		JOB_INSTR_ALWAYS((3ull << 56) | (1 << 16)),
		/* CALL rX:rX+1, rX+2 */
		JOB_INSTR_ALWAYS((32ull << 56) | (params->addr_reg << 40) |
				 (params->val_reg << 32)),
		/* MOV48 rX:rX+1, cycles_offset */
		JOB_INSTR_CYCLES((1ull << 56) | (params->cycle_reg << 48) |
				 (params->times_addr +
				  offsetof(struct panthor_job_profiling_data, cycles.after))),
		/* STORE_STATE cycles */
		JOB_INSTR_CYCLES((40ull << 56) | (params->cycle_reg << 40) | (1ll << 32)),
		/* MOV48 rX:rX+1, time_offset */
		JOB_INSTR_TIMESTAMP((1ull << 56) | (params->time_reg << 48) |
			  (params->times_addr +
			   offsetof(struct panthor_job_profiling_data, time.after))),
		/* STORE_STATE timer */
		JOB_INSTR_TIMESTAMP((40ull << 56) | (params->time_reg << 40) | (0ll << 32)),
		/* MOV48 rX:rX+1, sync_addr */
		JOB_INSTR_ALWAYS((1ull << 56) | (params->addr_reg << 48) | params->sync_addr),
		/* MOV48 rX+2, #1 */
		JOB_INSTR_ALWAYS((1ull << 56) | (params->val_reg << 48) | 1),
		/* WAIT(all) */
		JOB_INSTR_ALWAYS((3ull << 56) | (params->waitall_mask << 16)),
		/* SYNC_ADD64.system_scope.propage_err.nowait rX:rX+1, rX+2*/
		JOB_INSTR_ALWAYS((51ull << 56) | (0ull << 48) | (params->addr_reg << 40) |
				 (params->val_reg << 32) | (0 << 16) | 1),
		/* ERROR_BARRIER, so we can recover from faults at job boundaries. */
		JOB_INSTR_ALWAYS((47ull << 56)),
	};
	u32 pad;

	instrs->count = 0;

	/* NEED to be cacheline aligned to please the prefetcher. */
	static_assert(sizeof(instrs->buffer) % 64 == 0,
		      "panthor_job_ringbuf_instrs::buffer is not aligned on a cacheline");

	/* Make sure we have enough storage to store the whole sequence. */
	static_assert(ALIGN(ARRAY_SIZE(instr_seq), NUM_INSTRS_PER_CACHE_LINE) ==
		      ARRAY_SIZE(instrs->buffer),
		      "instr_seq vs panthor_job_ringbuf_instrs::buffer size mismatch");

	for (u32 i = 0; i < ARRAY_SIZE(instr_seq); i++) {
		/* If the profile mask of this instruction is not enabled, skip it. */
		if (instr_seq[i].profile_mask &&
		    !(instr_seq[i].profile_mask & params->profile_mask))
			continue;

		instrs->buffer[instrs->count++] = instr_seq[i].instr;
	}

	pad = ALIGN(instrs->count, NUM_INSTRS_PER_CACHE_LINE);
	memset(&instrs->buffer[instrs->count], 0,
	       (pad - instrs->count) * sizeof(instrs->buffer[0]));
	instrs->count = pad;
}

static const char *fence_get_driver_name(struct dma_fence *fence)
{
	return "panthor";
}

static const char *queue_fence_get_timeline_name(struct dma_fence *fence)
{
	return "queue-fence";
}

static void job_fence_free(struct dma_fence *fence)
{
	dma_fence_free(fence);
}

static const struct dma_fence_ops panthor_queue_fence_ops = {
	.get_driver_name = fence_get_driver_name,
	.get_timeline_name = queue_fence_get_timeline_name,
	.release = job_fence_free,
};

static struct dma_fence *queue_run_job(struct drm_sched_job *sched_job)
{
	struct panthor_job *job = container_of(sched_job, struct panthor_job, base);
	struct panthor_group *group = job->group;
	struct panthor_queue *queue = group->queues[job->queue_idx];
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_job_ringbuf_instrs instrs;
	struct panthor_job_cs_params cs_params;
	struct dma_fence *done_fence;
	int ret;

	/* Stream size is zero, nothing to do except making sure all previously
	 * submitted jobs are done before we signal the
	 * drm_sched_job::s_fence::finished fence.
	 */
	if (!job->call_info.size) {
		job->done_fence = dma_fence_get(queue->fence_ctx.last_fence);
		return dma_fence_get(job->done_fence);
	}

	ret = panthor_device_resume_and_get(ptdev);
	if (ret) {
		drm_err(&ptdev->base,
			"%s: panthor_device_resume_and_get failed: %d",
			__func__, ret);
		return ERR_PTR(ret);
	}

	mutex_lock(&sched->lock);
	if (!group_can_run(group)) {
		done_fence = ERR_PTR(-ECANCELED);
		goto out_unlock;
	}

	dma_fence_init(job->done_fence,
		       &panthor_queue_fence_ops,
		       &queue->fence_ctx.lock,
		       queue->fence_ctx.id,
		       atomic64_inc_return(&queue->fence_ctx.seqno));

	job->profiling.slot = queue->profiling.seqno++;
	if (queue->profiling.seqno == queue->profiling.slot_count)
		queue->profiling.seqno = 0;

	job->ringbuf.start = queue->iface.input->insert;

	get_job_cs_params(job, &cs_params);
	prepare_job_instrs(&cs_params, &instrs);
	copy_instrs_to_ringbuf(queue, job, &instrs);

	job->ringbuf.end = job->ringbuf.start + (instrs.count * sizeof(u64));

	panthor_job_get(&job->base);
	spin_lock(&queue->fence_ctx.lock);
	list_add_tail(&job->node, &queue->fence_ctx.in_flight_jobs);
	spin_unlock(&queue->fence_ctx.lock);

	wmb(); /* Ensure the ring buffer is updated before the INSERT register */

	queue->iface.input->extract = queue->iface.output->extract;
	queue->iface.input->insert = job->ringbuf.end;

	if (group->csg_id < 0) {
		/* If the queue is blocked, we want to keep the timeout running, so we
		 * can detect unbounded waits and kill the group when that happens.
		 * Otherwise, we suspend the timeout so the time we spend waiting for
		 * a CSG slot is not counted.
		 */
		if (!(group->blocked_queues & BIT(job->queue_idx)) &&
		    !queue->timeout_suspended) {
			queue->remaining_time = drm_sched_suspend_timeout(&queue->scheduler);
			queue->timeout_suspended = true;
		}

		group_schedule_locked(group, BIT(job->queue_idx));
	} else {
		gpu_write(ptdev, CSF_DOORBELL(group->doorbell_id), 1);
		if (!sched->pm.has_ref &&
		    !(group->blocked_queues & BIT(job->queue_idx))) {
			pm_runtime_get(ptdev->base.dev);
			sched->pm.has_ref = true;
		}
		panthor_devfreq_record_busy(sched->ptdev);
	}

	/* Update the last fence. */
	dma_fence_put(queue->fence_ctx.last_fence);
	queue->fence_ctx.last_fence = dma_fence_get(job->done_fence);

	done_fence = dma_fence_get(job->done_fence);

out_unlock:
	mutex_unlock(&sched->lock);
	pm_runtime_mark_last_busy(ptdev->base.dev);
	pm_runtime_put_autosuspend(ptdev->base.dev);

	return done_fence;
}

static enum drm_gpu_sched_stat queue_timedout_job(struct drm_sched_job *sched_job)
{
	struct panthor_job *job = container_of(sched_job, struct panthor_job, base);
	struct panthor_group *group = job->group;
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_queue *queue = group->queues[job->queue_idx];

	drm_warn(&ptdev->base, "job timeout: pid=%d, comm=%s, seqno=%llu\n",
		 group->task_info.pid, group->task_info.comm, job->done_fence->seqno);

	drm_WARN_ON(&ptdev->base, atomic_read(&sched->reset.in_progress));

	queue_stop(queue, job);

	mutex_lock(&sched->lock);
	panthor_group_set_timedout(group);

	if (group->csg_id >= 0) {
		panthor_sched_queue_tick(ptdev->scheduler, 0);
	} else {
		/* Remove from the run queues, so the scheduler can't
		 * pick the group on the next tick.
		 */
		panthor_group_term(group);
	}
	mutex_unlock(&sched->lock);

	queue_start(queue);

	return DRM_GPU_SCHED_STAT_RESET;
}

static void queue_free_job(struct drm_sched_job *sched_job)
{
	drm_sched_job_cleanup(sched_job);
	panthor_job_put(sched_job);
}

static const struct drm_sched_backend_ops panthor_queue_sched_ops = {
	.run_job = queue_run_job,
	.timedout_job = queue_timedout_job,
	.free_job = queue_free_job,
};

static u32 calc_job_credits(u32 profile_mask)
{
	struct panthor_job_ringbuf_instrs instrs;
	struct panthor_job_cs_params params = {
		.profile_mask = profile_mask,
	};

	prepare_job_instrs(&params, &instrs);
	return instrs.count;
}

static u32 calc_profiling_ringbuf_num_slots(struct panthor_device *ptdev,
					    u32 cs_ringbuf_size)
{
	u32 min_profiled_job_instrs = U32_MAX;
	u32 last_flag = fls(PANTHOR_DEVICE_PROFILING_ALL);

	/*
	 * We want to calculate the minimum size of a profiled job's CS,
	 * because since they need additional instructions for the sampling
	 * of performance metrics, they might take up further slots in
	 * the queue's ringbuffer. This means we might not need as many job
	 * slots for keeping track of their profiling information. What we
	 * need is the maximum number of slots we should allocate to this end,
	 * which matches the maximum number of profiled jobs we can place
	 * simultaneously in the queue's ring buffer.
	 * That has to be calculated separately for every single job profiling
	 * flag, but not in the case job profiling is disabled, since unprofiled
	 * jobs don't need to keep track of this at all.
	 */
	for (u32 i = 0; i < last_flag; i++) {
		min_profiled_job_instrs =
			min(min_profiled_job_instrs, calc_job_credits(BIT(i)));
	}

	return DIV_ROUND_UP(cs_ringbuf_size, min_profiled_job_instrs * sizeof(u64));
}

static void update_fdinfo_stats(struct panthor_job *job)
{
	struct panthor_group *group = job->group;
	struct panthor_queue *queue = group->queues[job->queue_idx];
	struct panthor_gpu_usage *fdinfo = &group->fdinfo.data;
	struct panthor_job_profiling_data *slots = queue->profiling.slots->kmap;
	struct panthor_job_profiling_data *data = &slots[job->profiling.slot];

	scoped_guard(spinlock, &group->fdinfo.lock) {
		if (job->profiling.mask & PANTHOR_DEVICE_PROFILING_CYCLES)
			fdinfo->cycles += data->cycles.after - data->cycles.before;
		if (job->profiling.mask & PANTHOR_DEVICE_PROFILING_TIMESTAMP)
			fdinfo->time += data->time.after - data->time.before;
	}
}

void panthor_fdinfo_gather_group_samples(struct panthor_file *pfile)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_group *group;
	unsigned long i;

	if (IS_ERR_OR_NULL(gpool))
		return;

	xa_lock(&gpool->xa);
	xa_for_each(&gpool->xa, i, group) {
		guard(spinlock)(&group->fdinfo.lock);
		pfile->stats.cycles += group->fdinfo.data.cycles;
		pfile->stats.time += group->fdinfo.data.time;
		group->fdinfo.data.cycles = 0;
		group->fdinfo.data.time = 0;
	}
	xa_unlock(&gpool->xa);
}

static struct panthor_queue *
group_create_queue(struct panthor_group *group,
		   const struct drm_panthor_queue_create *args,
		   int queue_idx)
{
	struct drm_gpu_scheduler *drm_sched;
	struct panthor_queue *queue;
	int ret;
	u32 ringbuf_size;
	u32 csg_user_input_alloc_size = PAGE_SIZE;

	if (args->pad[0] || args->pad[1] || args->pad[2] || args->pad2[0] || args->pad2[1])
		return ERR_PTR(-EINVAL);

	if (args->trace_buffer_mmap_offset || args->trace_buffer_write_idx_offset)
		return ERR_PTR(-EINVAL);

	if (args->ringbuf_size < SZ_4K || args->ringbuf_size > SZ_512K ||
	    !is_power_of_2(args->ringbuf_size))
		return ERR_PTR(-EINVAL);

	if (args->priority > CSF_MAX_QUEUE_PRIO)
		return ERR_PTR(-EINVAL);

	if (args->ringbuf_offset || args->trace_buffer_mmap_offset)
		return ERR_PTR(-EINVAL);

	if (!group->uses_tracebuf &&
	    (args->trace_buffer_size || args->trace_event_size || args->trace_event_state))
		return ERR_PTR(-EINVAL);

	if (group->uses_tracebuf &&
	    (!args->trace_event_size || !is_power_of_2(args->trace_buffer_size) ||
	     args->trace_buffer_size <= (args->trace_event_size *
					 group->ptdev->instr_info.trace_write_idx_update_rate)))
		return ERR_PTR(-EINVAL);

	queue = kzalloc(sizeof(*queue), GFP_KERNEL);
	if (!queue)
		return ERR_PTR(-ENOMEM);

	queue->fence_ctx.id = dma_fence_context_alloc(1);
	init_rcu_head(&queue->rcu);
	spin_lock_init(&queue->fence_ctx.lock);
	INIT_LIST_HEAD(&queue->fence_ctx.in_flight_jobs);
	INIT_LIST_HEAD(&queue->events);

	queue->priority = args->priority;

	queue->ringbuf_size = args->ringbuf_size;
	ringbuf_size = args->ringbuf_size;

	if (panthor_hw_has_issue(group->ptdev, PANTHOR_HW_ISSUE_3886865))
		ringbuf_size += GPU_QUEUE_BUFFER_PADDING;

	queue->ringbuf = panthor_kernel_bo_create(group->ptdev, group->vm,
						  ringbuf_size,
						  DRM_PANTHOR_BO_DUMP_ON_CRASH,
						  0,
						  DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
						  DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED,
						  PANTHOR_VM_KERNEL_AUTO_VA, "ring_buf");
	if (IS_ERR(queue->ringbuf)) {
		ret = PTR_ERR(queue->ringbuf);
		goto err_free_queue;
	}

	ret = panthor_kernel_bo_vmap(queue->ringbuf);
	if (ret)
		goto err_free_queue;

	if (group->user_submit) {
		ret = drm_vma_node_allow(&queue->ringbuf->obj->vma_node, group->pfile->drm_file);
		if (ret)
			goto err_free_queue;

		ret = drm_gem_create_mmap_offset(queue->ringbuf->obj);
		if (ret) {
			drm_vma_node_revoke(&queue->ringbuf->obj->vma_node, group->pfile->drm_file);
			goto err_free_queue;
		}

		queue->ringbuf_offset = drm_vma_node_offset_addr(&queue->ringbuf->obj->vma_node);
	}

	if (group->ptdev->fw->iface_ops->get_csg_user_input_alloc_size)
		csg_user_input_alloc_size =
			group->ptdev->fw->iface_ops->get_csg_user_input_alloc_size(group->ptdev);

	queue->iface.input = group->user_io_mem->kmap +
		(queue_idx * CS_USER_INPUT_BLOCK_SIZE);
	queue->iface.output = group->user_io_mem->kmap + csg_user_input_alloc_size +
		(queue_idx * CS_USER_OUTPUT_BLOCK_SIZE);

	if (!(group->user_io_mem->flags & DRM_PANTHOR_KBO_SKIP_GPU_MAP)) {
		queue->iface.input_fw_va = panthor_kernel_bo_gpuva(group->user_io_mem) +
			(queue_idx * CS_USER_INPUT_BLOCK_SIZE);
		queue->iface.output_fw_va = panthor_kernel_bo_gpuva(group->user_io_mem) +
			csg_user_input_alloc_size + (queue_idx * CS_USER_OUTPUT_BLOCK_SIZE);
	}

	if (group->uses_tracebuf) {
		queue->tracebuf = panthor_kernel_bo_create(group->ptdev, group->vm,
							   args->trace_buffer_size,
							   0,
							   0,
							   DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
							   DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED,
							   PANTHOR_VM_KERNEL_AUTO_VA, "trace_buf");
		ret = PTR_ERR_OR_ZERO(queue->tracebuf);
		if (ret)
			goto err_free_queue;

		ret = drm_vma_node_allow(&queue->tracebuf->obj->vma_node, group->pfile->drm_file);
		if (ret)
			goto err_free_queue;

		ret = drm_gem_create_mmap_offset(queue->tracebuf->obj);
		if (ret) {
			drm_vma_node_revoke(&queue->tracebuf->obj->vma_node,
						group->pfile->drm_file);
			goto err_free_queue;
		}

		queue->trace_buffer_offset_ptr =
			panthor_kernel_bo_gpuva(group->trace_index_buffer) +
			queue_idx * sizeof(u64);
		queue->trace_event_size = args->trace_event_size;
		queue->trace_event_state = args->trace_event_state;
		queue->trace_buffer_mmap_offset =
					drm_vma_node_offset_addr(&queue->tracebuf->obj->vma_node);
	}

	queue->profiling.slot_count =
		calc_profiling_ringbuf_num_slots(group->ptdev, args->ringbuf_size);

	queue->profiling.slots =
		panthor_kernel_bo_create(group->ptdev, group->vm,
					 queue->profiling.slot_count *
					 sizeof(struct panthor_job_profiling_data),
					 DRM_PANTHOR_BO_NO_MMAP,
					 0,
					 DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
					 DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED,
					 PANTHOR_VM_KERNEL_AUTO_VA, "profiling_slots");

	if (IS_ERR(queue->profiling.slots)) {
		ret = PTR_ERR(queue->profiling.slots);
		goto err_free_queue;
	}

	ret = panthor_kernel_bo_vmap(queue->profiling.slots);
	if (ret)
		goto err_free_queue;

	down_read(&group->ptdev->scheduler->job_timeout_lock);
	const struct drm_sched_init_args sched_args = {
		.ops = &panthor_queue_sched_ops,
		.submit_wq = group->ptdev->scheduler->wq,
		.num_rqs = 1,
		/*
		 * The credit limit argument tells us the total number of
		 * instructions across all CS slots in the ringbuffer, with
		 * some jobs requiring twice as many as others, depending on
		 * their profiling status.
		 */
		.credit_limit = args->ringbuf_size / sizeof(u64),
		.timeout = group->ptdev->scheduler->job_timeout,
		.timeout_wq = group->ptdev->reset.wq,
		.name = "panthor-queue",
		.dev = group->ptdev->base.dev,
	};

	ret = drm_sched_init(&queue->scheduler, &sched_args);
	up_read(&group->ptdev->scheduler->job_timeout_lock);
	if (ret)
		goto err_free_queue;

	drm_sched = &queue->scheduler;
	ret = drm_sched_entity_init(&queue->entity, 0, &drm_sched, 1, NULL);
	if (ret)
		goto err_sched_fini;

	return queue;

err_sched_fini:
	drm_sched_fini(&queue->scheduler);
err_free_queue:
	group_free_queue(group, queue);
	return ERR_PTR(ret);
}

static void group_init_task_info(struct panthor_group *group)
{
	struct task_struct *task = current->group_leader;

	group->task_info.pid = task->pid;
	get_task_comm(group->task_info.comm, task);
}

static void add_group_kbo_sizes(struct panthor_device *ptdev,
				struct panthor_group *group)
{
	struct panthor_queue *queue;
	int i;

	if (drm_WARN_ON(&ptdev->base, IS_ERR_OR_NULL(group)))
		return;
	if (drm_WARN_ON(&ptdev->base, ptdev != group->ptdev))
		return;

	if (group->suspend_buf)
		group->fdinfo.kbo_sizes += group->suspend_buf->obj->size;
	if (group->protm_suspend_buf)
		group->fdinfo.kbo_sizes += group->protm_suspend_buf->obj->size;
	if (group->syncobjs)
		group->fdinfo.kbo_sizes += group->syncobjs->obj->size;

	for (i = 0; i < group->queue_count; i++) {
		queue = group->queues[i];
		if (drm_WARN_ON(&ptdev->base, !queue))
			continue;

		if (queue->ringbuf)
			group->fdinfo.kbo_sizes += queue->ringbuf->obj->size;
		if (queue->iface.mem)
			group->fdinfo.kbo_sizes += queue->iface.mem->obj->size;
		if (queue->profiling.slots)
			group->fdinfo.kbo_sizes += queue->profiling.slots->obj->size;
	}
}

#define MAX_GROUPS_PER_POOL		128

/*
 * Allocate a device-wide group handle from the scheduler handle pool.
 * @handle receives the reserved xarray index used as the group handle.
 */
static int panthor_group_alloc_handle(struct panthor_scheduler *sched, u32 *handle)
{
	int ret;

	ret = xa_alloc_cyclic(&sched->group_handles, handle, NULL,
			      XA_LIMIT(1, U32_MAX), &sched->next_group_handle,
			      GFP_KERNEL);

	return ret == -EBUSY ? -ENOSPC : ret;
}

static void panthor_group_free_handle(struct panthor_scheduler *sched, u32 handle)
{
	xa_erase(&sched->group_handles, handle);
}


static void group_sync_upd_work(struct work_struct *work)
{
	struct panthor_group *group =
		container_of(work, struct panthor_group, sync_upd_work);
	struct panthor_job *job, *job_tmp;
	LIST_HEAD(done_jobs);
	u32 queue_idx;
	bool cookie;

	if (drm_WARN_ON(&group->ptdev->base, group->user_submit))
		return;

	cookie = dma_fence_begin_signalling();
	for (queue_idx = 0; queue_idx < group->queue_count; queue_idx++) {
		struct panthor_queue *queue = group->queues[queue_idx];
		void *syncobj;

		if (!queue)
			continue;

		syncobj = group->syncobjs->kmap + (queue_idx * PANTHOR_SYNCOBJ64_SIZE);

		spin_lock(&queue->fence_ctx.lock);
		list_for_each_entry_safe(job, job_tmp, &queue->fence_ctx.in_flight_jobs, node) {
			u64 value;

			if (!job->call_info.size)
				continue;

			value = panthor_syncobj_ptr64_get_value(syncobj);
			if (value < job->done_fence->seqno)
				break;

			list_move_tail(&job->node, &done_jobs);
			dma_fence_signal_locked(job->done_fence);
		}
		spin_unlock(&queue->fence_ctx.lock);
	}
	dma_fence_end_signalling(cookie);

	list_for_each_entry_safe(job, job_tmp, &done_jobs, node) {
		if (job->profiling.mask)
			update_fdinfo_stats(job);
		list_del_init(&job->node);
		panthor_job_put(&job->base);
	}

	group_put(group);
}

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
void panthor_group_queue_tiler_oom_work(struct panthor_group *group)
{
	struct panthor_scheduler *sched = group->ptdev->scheduler;

	guard(spinlock_irqsave)(&sched->interrupt_lock);

	if (list_empty(&group->tiler_oom_node)) {
		group_get(group);
		list_add_tail(&group->tiler_oom_node,
			      &sched->pending_group_tiler_oom_work);
		panthor_sched_queue_kthread_work(sched, PANTHOR_SCHED_WORK_GROUP_TILER_OOM);
	}
}

static bool panthor_sched_group_tiler_oom_kthread_idle(struct panthor_scheduler *sched)
{
	bool no_pending_groups;

	guard(spinlock_irqsave)(&sched->interrupt_lock);
	no_pending_groups = list_empty(&sched->pending_group_tiler_oom_work);

	return no_pending_groups && !atomic_read(&sched->kthread_active);
}

static void panthor_sched_drain_group_tiler_oom_work_after_unplug(struct panthor_scheduler *sched)
{
	wait_event(sched->sched_waitqueue,
		   panthor_sched_group_tiler_oom_kthread_idle(sched));
}

static void panthor_group_pool_queue_sync_update_work(struct panthor_file *pfile)
{
	struct panthor_scheduler *sched = pfile->ptdev->scheduler;
	struct panthor_group_pool *gpool;

	guard(spinlock_irqsave)(&sched->interrupt_lock);
	gpool = pfile->groups;
	if (gpool && !gpool->sync_upd_destroyed && list_empty(&gpool->sync_upd_node)) {
		list_add_tail(&gpool->sync_upd_node,
			      &sched->pending_group_pool_sync_upd_work);
		panthor_sched_queue_kthread_work(sched, PANTHOR_SCHED_WORK_GROUP_POOL_SYNC_UPDATE);
	}
}

static void panthor_group_pool_cancel_sync_update_work(struct panthor_group_pool *gpool)
{
	struct panthor_scheduler *sched = gpool->pfile->ptdev->scheduler;
	unsigned long flags;

	spin_lock_irqsave(&sched->interrupt_lock, flags);
	gpool->sync_upd_destroyed = true;
	list_del_init(&gpool->sync_upd_node);
	spin_unlock_irqrestore(&sched->interrupt_lock, flags);

	wait_event(sched->sched_waitqueue,
		   !atomic_read(&sched->kthread_active));
}

static void panthor_group_pool_detach_from_file(struct panthor_group_pool *gpool)
{
	struct panthor_scheduler *sched = gpool->pfile->ptdev->scheduler;
	unsigned long flags;

	mutex_lock(&sched->lock);
	spin_lock_irqsave(&sched->interrupt_lock, flags);
	gpool->pfile->groups = NULL;
	spin_unlock_irqrestore(&sched->interrupt_lock, flags);
	mutex_unlock(&sched->lock);
}
#endif

static int handle_scratch_buf_bo(struct panthor_vm *vm, u64 va)
{
	u64 bo_offset;
	struct panthor_gem_object *bo =
		panthor_vm_get_bo_for_va(vm, va, &bo_offset);
	int ret = 0;

	if (IS_ERR_OR_NULL(bo))
		return -EINVAL;

	if (bo_offset != 0)
		ret = -EINVAL;
	else
		panthor_vm_update_bo_reclaim_lru_purgeable(bo);

	drm_gem_object_put(&bo->base);

	return ret;
}

/**
 * panthor_group_create() - Create group.
 * @pfile: Panthor file.
 * @group_args: Arguments used for creation of group.
 * @queue_args: Arguments used for creation of queues.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_group_create(struct panthor_file *pfile,
			 struct drm_panthor_group_create *group_args,
			 struct drm_panthor_queue_create *queue_args)
{
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = NULL;
	u32 version;
	bool has_dvs_buf;
	u32 i;
	int ret;

	if (group_args->flags &
	    ~(DRM_PANTHOR_GROUP_CREATE_USER_SUBMIT |
	      DRM_PANTHOR_GROUP_CREATE_USE_TRACE_BUFFER |
	      DRM_PANTHOR_GROUP_CREATE_USER_TILER_OOM_HANDLER_ENABLED))
		return -EINVAL;

	if (group_args->priority >= PANTHOR_CSG_PRIORITY_COUNT)
		return -EINVAL;

	if (group_args->comp_pri_ratio > 0xf)
		return -EINVAL;

	if (group_args->user_io_mmap_offset || group_args->doorbell_mmap_offset)
		return -EINVAL;

	if ((group_args->compute_core_mask & ~ptdev->gpu_info.shader_present) ||
	    (group_args->fragment_core_mask & ~ptdev->gpu_info.shader_present) ||
	    (group_args->tiler_core_mask & ~ptdev->gpu_info.tiler_present) ||
	    (group_args->neural_core_mask & ~ptdev->gpu_info.neural_present))
		return -EINVAL;


	if (hweight64(group_args->compute_core_mask) < group_args->max_compute_cores ||
	    hweight64(group_args->fragment_core_mask) < group_args->max_fragment_cores ||
	    hweight64(group_args->tiler_core_mask) < group_args->max_tiler_cores ||
	    hweight64(group_args->neural_core_mask) < group_args->max_neural_cores)
		return -EINVAL;


	group = kzalloc(sizeof(*group), GFP_KERNEL);
	if (!group)
		return -ENOMEM;

	group->priv = group_alloc_priv_data();
	if (!group->priv) {
		kfree(group);
		return -ENOMEM;
	}

	spin_lock_init(&group->fatal_lock);
	kref_init(&group->refcount);
	group->state = PANTHOR_CS_GROUP_CREATED;
	group->csg_id = -1;
	group->doorbell_id = -1;

	group->ptdev = ptdev;
	group->pfile = pfile;
	group->max_compute_cores = group_args->max_compute_cores;
	group->compute_core_mask = group_args->compute_core_mask;
	group->max_fragment_cores = group_args->max_fragment_cores;
	group->fragment_core_mask = group_args->fragment_core_mask;
	group->max_tiler_cores = group_args->max_tiler_cores;
	group->tiler_core_mask = group_args->tiler_core_mask;
	group->max_neural_cores = group_args->max_neural_cores;
	group->neural_core_mask = group_args->neural_core_mask;
	group->comp_pri_threshold = group_args->comp_pri_threshold;
	group->comp_pri_ratio = group_args->comp_pri_ratio;
	group->fragment_limit = group_args->fragment_limit;
	group->priority = group_args->priority;
	group->aid = pfile->aid;
	group->vm_fault = false;

	INIT_LIST_HEAD(&group->wait_node);
	INIT_LIST_HEAD(&group->run_node);
	INIT_LIST_HEAD(&group->vm_node);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	INIT_LIST_HEAD(&group->tiler_oom_node);
#else
	INIT_WORK(&group->tiler_oom_work, group_tiler_oom_work);
#endif

	INIT_WORK(&group->term_work, group_term_work);
	INIT_WORK(&group->sync_upd_work, group_sync_upd_work);
	INIT_WORK(&group->release_work, group_release_work);

	if (group_args->flags & DRM_PANTHOR_GROUP_CREATE_USER_SUBMIT) {
		group->user_submit = true;

		if (group_args->eventfd_sync_update >= 0) {
			group->eventfd_sync_update_ctx = eventfd_ctx_fdget(
				group_args->eventfd_sync_update);
			ret = PTR_ERR_OR_ZERO(group->eventfd_sync_update_ctx);
			if (ret)
				goto err_put_group;
		}

		if (group_args->eventfd_group_state >= 0) {
			group->eventfd_group_state_ctx = eventfd_ctx_fdget(
				group_args->eventfd_group_state);
			ret = PTR_ERR_OR_ZERO(group->eventfd_group_state_ctx);
			if (ret)
				goto err_put_group;
		}
	}

	group->vm = panthor_vm_pool_get_vm(pfile->vms, group_args->vm_id);
	if (!group->vm) {
		ret = -EINVAL;
		goto err_put_group;
	}

	if (group_args->flags & DRM_PANTHOR_GROUP_CREATE_USE_TRACE_BUFFER) {
		const u32 trace_index_buf_size = DIV_ROUND_UP(
			group_args->queues.count * sizeof(u64), PAGE_SIZE) << PAGE_SHIFT;

		group->uses_tracebuf = true;
		group->trace_index_buffer = panthor_kernel_bo_create(
			group->ptdev, group->vm, trace_index_buf_size,
			0,
			0,
			DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
			DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED,
			PANTHOR_VM_KERNEL_AUTO_VA, "trace_index_buf");
		ret = PTR_ERR_OR_ZERO(group->trace_index_buffer);
		if (ret)
			goto err_put_group;

		ret = drm_vma_node_allow(&group->trace_index_buffer->obj->vma_node,
					 group->pfile->drm_file);
		if (ret)
			goto err_put_group;

		ret = drm_gem_create_mmap_offset(group->trace_index_buffer->obj);
		if (ret) {
			drm_vma_node_revoke(&group->trace_index_buffer->obj->vma_node,
					    group->pfile->drm_file);
			goto err_put_group;
		}
		group->trace_index_buffer_mmap_offset = drm_vma_node_offset_addr(
			&group->trace_index_buffer->obj->vma_node);
	}

	group->user_tiler_oom_handler_enabled =
		group_args->flags & DRM_PANTHOR_GROUP_CREATE_USER_TILER_OOM_HANDLER_ENABLED;

	group->suspend_buf = panthor_sched_alloc_suspend_buf_mem(ptdev);
	if (IS_ERR(group->suspend_buf)) {
		ret = PTR_ERR(group->suspend_buf);
		group->suspend_buf = NULL;
		goto err_put_group;
	}

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED)) {
		group->protm_suspend_buf = panthor_sched_alloc_protm_suspend_buf_mem(ptdev);
		if (IS_ERR(group->protm_suspend_buf)) {
			ret = PTR_ERR(group->protm_suspend_buf);
			group->protm_suspend_buf = NULL;
			goto err_put_group;
		}
	}

	group->user_io_mem = panthor_sched_alloc_csg_user_io_mem(ptdev);
	if (IS_ERR(group->user_io_mem)) {
		ret = PTR_ERR(group->user_io_mem);
		group->user_io_mem = NULL;
		goto err_put_group;
	}

	group->csg_iface_mem = panthor_sched_alloc_csg_iface_mem(ptdev);
	if (IS_ERR(group->csg_iface_mem)) {
		ret = PTR_ERR(group->csg_iface_mem);
		group->csg_iface_mem = NULL;
		goto err_put_group;
	}

	if (group->user_submit) {
		ret = drm_vma_node_allow(&group->user_io_mem->obj->vma_node,
					group->pfile->drm_file);
		if (ret)
			goto err_put_group;

		ret = drm_gem_create_mmap_offset(group->user_io_mem->obj);
		if (ret) {
			drm_vma_node_revoke(&group->user_io_mem->obj->vma_node,
						group->pfile->drm_file);
			goto err_put_group;
		}
	}

	version = panthor_fw_csf_version(ptdev);

	has_dvs_buf = panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED) ||
		(version >= CSF_IFACE_VERSION(3, 2, 0));

	if (!has_dvs_buf && group_args->dvs_buf) {
		ret = -EINVAL;
		goto err_put_group;
	} else if (has_dvs_buf &&
			((CSG_DVS_BUF_POINTER_GET(group_args->dvs_buf) &&
			!CSG_DVS_BUF_SIZE_GET(group_args->dvs_buf)) ||
			(!CSG_DVS_BUF_POINTER_GET(group_args->dvs_buf) &&
			CSG_DVS_BUF_SIZE_GET(group_args->dvs_buf)))) {
		ret = -EINVAL;
		goto err_put_group;
	}

	if ((CSG_DVS_BUF_SIZE_GET(group_args->dvs_buf) > 0) &&
			handle_scratch_buf_bo(group->vm,
					      CSG_DVS_BUF_POINTER_GET(group_args->dvs_buf))) {
		ret = -EINVAL;
		goto err_put_group;
	}

	group->dvs_buf = group_args->dvs_buf;

	if (!group->user_submit) {
		u32 bo_flags = group->ptdev->coherent ? DRM_PANTHOR_BO_WB_MMAP : 0;
		u32 kbo_flags = 0;

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
		bo_flags |= DRM_PANTHOR_BO_FOR_SYNC_MEM;
		kbo_flags = DRM_PANTHOR_KBO_SKIP_GPU_MAP;
#endif
		group->syncobjs = panthor_kernel_bo_create(ptdev, group->vm,
							   group_args->queues.count *
							   PANTHOR_SYNCOBJ64_SIZE,
							   DRM_PANTHOR_BO_NO_MMAP | bo_flags,
							   kbo_flags,
							   DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
							   DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED |
							   DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT,
							   PANTHOR_VM_KERNEL_AUTO_VA, "syncobjs");
		if (IS_ERR(group->syncobjs)) {
			ret = PTR_ERR(group->syncobjs);
			goto err_put_group;
		}

		ret = panthor_kernel_bo_vmap(group->syncobjs);
		if (ret)
			goto err_put_group;

		memset(group->syncobjs->kmap, 0,
		       group_args->queues.count * PANTHOR_SYNCOBJ64_SIZE);
	}

	for (i = 0; i < group_args->queues.count; i++) {
		group->queues[i] = group_create_queue(group, &queue_args[i], i);
		if (IS_ERR(group->queues[i])) {
			ret = PTR_ERR(group->queues[i]);
			group->queues[i] = NULL;
			goto err_put_group;
		}

		group->queue_count++;
	}

	group->idle_queues = GENMASK(group->queue_count - 1, 0);

	ret = xa_alloc(&gpool->id_xa, &group->gid, group,
		       XA_LIMIT(1, MAX_GROUPS_PER_POOL), GFP_KERNEL);
	if (ret)
		goto err_put_group;

	ret = panthor_group_alloc_handle(sched, &group->handle);
	if (ret)
		goto err_erase_id;

	ret = xa_err(xa_store(&gpool->xa, group->handle, group, GFP_KERNEL));
	if (ret)
		goto err_free_handle;

	group_args->group_handle = group->handle;

	if (group->user_submit) {
		panthor_sched_set_user_mmap_offsets(group, group_args, group->gid);
		for (i = 0; i < group_args->queues.count; i++) {
			/* copy to queue_args so these values can be returned to user */
			queue_args[i].ringbuf_offset = group->queues[i]->ringbuf_offset;
		}
	}

	if (group->uses_tracebuf) {
		group_args->trace_index_buffer_mmap_offset = group->trace_index_buffer_mmap_offset;
		for (i = 0; i < group_args->queues.count; i++) {
			/* copy to queue_args so these values can be returned to user */
			queue_args[i].trace_buffer_write_idx_offset = i * sizeof(u64);
			queue_args[i].trace_buffer_mmap_offset =
							group->queues[i]->trace_buffer_mmap_offset;
		}
	}

	mutex_lock(&sched->reset.lock);
	mutex_lock(&sched->lock);
	if (panthor_sched_reset_in_progress(sched, group))
		panthor_group_stop(group);
	else
		list_add_tail(&group->run_node,
			      &sched->groups.idle[group->priority]);

	mutex_unlock(&sched->lock);
	mutex_unlock(&sched->reset.lock);

	add_group_kbo_sizes(group->ptdev, group);
	spin_lock_init(&group->fdinfo.lock);

	group_init_task_info(group);

	xa_set_mark(&gpool->xa, group->handle, GROUP_REGISTERED);

	return 0;

err_free_handle:
	panthor_group_free_handle(sched, group->handle);
err_erase_id:
	xa_erase(&gpool->id_xa, group->gid);
err_put_group:
	group_put(group);
	return ret;
}

/**
 * panthor_group_destroy() - Destroy group.
 * @pfile: Panthor file.
 * @group_handle: Handle of group to be destroyed.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_group_destroy(struct panthor_file *pfile, u32 group_handle)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group;

	if (!xa_get_mark(&gpool->xa, group_handle, GROUP_REGISTERED))
		return -EINVAL;

	group = xa_erase(&gpool->xa, group_handle);
	if (!group)
		return -EINVAL;

	panthor_group_free_handle(sched, group_handle);

	if (group->gid)
		xa_erase(&gpool->id_xa, group->gid);

	if (group->trace_index_buffer_mmap_offset)
		drm_vma_node_revoke(&group->trace_index_buffer->obj->vma_node, pfile->drm_file);

	if (group->user_io_mem)
		drm_vma_node_revoke(&group->user_io_mem->obj->vma_node, group->pfile->drm_file);

	for (u32 i = 0; i < group->queue_count; i++) {
		struct panthor_queue *queue = group->queues[i];

		if (queue) {
			if (queue->ringbuf_offset)
				drm_vma_node_revoke(&queue->ringbuf->obj->vma_node,
					pfile->drm_file);

			if (queue->trace_buffer_mmap_offset)
				drm_vma_node_revoke(&queue->tracebuf->obj->vma_node,
					pfile->drm_file);

			if (!list_empty(&queue->events)) {
				struct panthor_queue_event *evt, *evt_tmp;

				list_for_each_entry_safe(evt, evt_tmp, &queue->events, link) {
					list_del(&evt->link);
					kfree(evt);
				}
			}
		}
	}

	panthor_group_cleanup(sched, group);

	group_put(group);
	return 0;
}

/**
 * panthor_sched_immediate_tick() - Force a scheduler tick to occur.
 * @ptdev: Device.
 */
void panthor_sched_immediate_tick(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	panthor_sched_queue_tick(sched, 0);
}

/**
 * panthor_sched_report_mmu_fault() - Report MMU faults to the scheduler.
 * @ptdev: Pointer to panthor device.
 */
void panthor_sched_report_mmu_fault(struct panthor_device *ptdev)
{
	/* Force a tick to immediately kill faulty groups. */
	if (ptdev->scheduler)
		panthor_sched_immediate_tick(ptdev);
}

/**
 * panthor_sched_pre_suspend() - Release runtime PM reference held by
 *                               scheduler before suspend.
 * @ptdev: Device.
 */
void panthor_sched_pre_suspend(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	if (!sched)
		return;

	mutex_lock(&sched->lock);
	if (sched->pm.has_ref) {
		pm_runtime_put_noidle(ptdev->base.dev);
		sched->pm.has_ref = false;
	}
	mutex_unlock(&sched->lock);

}

/**
 * panthor_sched_disable_tick() - Disable the scheduler tick.
 * @ptdev: Device.
 */
void panthor_sched_disable_tick(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	if (!sched)
		return;

	panthor_sched_disable_and_drain_tick_work(sched);
}

/**
 * panthor_sched_enable_tick() - Enable the scheduler tick.
 * @ptdev: Device.
 */
void panthor_sched_enable_tick(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	if (!sched)
		return;

	panthor_sched_enable_tick_work(sched);
}

static void panthor_sched_stop_all_groups_from_list(struct list_head *list, size_t count)
{
	struct panthor_group *group, *group_tmp;
	u32 i;

	for (i = 0; i < count; i++) {
		list_for_each_entry_safe(group, group_tmp, &list[i], run_node) {
			panthor_group_stop(group);
		}
	}
}

/**
 * panthor_sched_sync_update() - Schedule a sync update.
 * @pfile: File.
 */
void panthor_sched_sync_update(struct panthor_file *pfile)
{
	trace_panthor_device_generic_marker(pfile->ptdev, "sched", "sync_update");

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_group_pool_queue_sync_update_work(pfile);
#else
	sched_queue_work(pfile->ptdev->scheduler, sync_upd);
#endif
}

/**
 * panthor_sched_sync_update_eval_blocked_groups_locked() - Evaluate blocked
 * groups after a GPU-originated sync update.
 * @pfile: File.
 *
 * Caller must hold the scheduler lock.
 */
void panthor_sched_sync_update_eval_blocked_groups_locked(struct panthor_file *pfile)
{
	struct panthor_scheduler *sched = pfile->ptdev->scheduler;

	lockdep_assert_held(&sched->lock);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_am_sched_sync_update_eval_blocked_groups_locked(pfile);
#else
	sched_queue_work(sched, sync_upd);
#endif
}

/**
 * panthor_sched_sync_update_now() - Do a synchronous sync update.
 * @pfile: File.
 */
void panthor_sched_sync_update_now(struct panthor_file *pfile)
{
	trace_panthor_device_generic_marker(pfile->ptdev, "sched", "sync_update_now");
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_am_sync_update_now(pfile);
#endif
}

static void panthor_sched_term_active_ctx_grps(struct panthor_device *ptdev)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_am_sched_term_active_ctx_grps(ptdev);
#else
	panthor_csf_sched_term_active_ctx_grps(ptdev);
#endif
}

/**
 * panthor_sched_pre_reset() - Stop reset-sensitive scheduler work before GPU reset.
 * @ptdev: Device.
 */
void panthor_sched_pre_reset(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = ptdev->scheduler;

	mutex_lock(&sched->reset.lock);
	atomic_set(&sched->reset.in_progress, true);

	/* Stop the scheduler works that must not run while the GPU is being
	 * reset. The exception to this is group pool's SYNC update work, since
	 * dropping those requests could leave userspace-signalled
	 * sync objects unevaluated.
	 */
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	cancel_work_sync(&sched->sync_upd_work);
#endif
	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED))
		panthor_sched_cancel_fw_events_work(ptdev);
	panthor_sched_cancel_tick_work_sync(sched);

	panthor_sched_handle_protm_fault(ptdev);

	panthor_sched_suspend(ptdev);

	mutex_lock(&sched->lock);
	if (panthor_fw_is_hanging(ptdev))
		panthor_sched_term_active_ctx_grps(ptdev);
	/* Stop all groups that might still accept jobs, so we don't get passed
	 * new jobs while we're resetting.
	 */
	panthor_sched_stop_all_groups_from_list(sched->groups.runnable,
						ARRAY_SIZE(sched->groups.runnable));

	panthor_sched_stop_all_groups_from_list(sched->groups.idle,
						ARRAY_SIZE(sched->groups.idle));

	mutex_unlock(&sched->lock);
	mutex_unlock(&sched->reset.lock);
}

/**
 * panthor_sched_unplug() - Unplug scheduler from driver.
 * @ptdev: Device.
 */
void panthor_sched_unplug(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched = READ_ONCE(ptdev->scheduler);

	if (!sched)
		return;

	panthor_sched_disable_and_drain_tick_work(sched);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_am_sched_unplug(ptdev);
	panthor_sched_drain_group_tiler_oom_work_after_unplug(sched);
#else
	panthor_csf_sched_unplug(ptdev);
#endif
}

static void panthor_sched_fini(struct drm_device *ddev, void *res)
{
	struct panthor_scheduler *sched = res;
	int prio;

	if (!sched || !sched->csg_slot_count)
		return;

	if (sched->kthread) {
		atomic_set(&sched->kthread_running, 0);
		complete(&sched->kthread_signal);
		kthread_stop(sched->kthread);
		sched->kthread = NULL;
	}

	if (sched->wq)
		destroy_workqueue(sched->wq);

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	if (sched->heap_alloc_wq)
		destroy_workqueue(sched->heap_alloc_wq);
#endif

	for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1; prio >= 0; prio--) {
		drm_WARN_ON(ddev, !list_empty(&sched->groups.runnable[prio]));
		drm_WARN_ON(ddev, !list_empty(&sched->groups.idle[prio]));
	}

	drm_WARN_ON(ddev, !list_empty(&sched->groups.waiting));

	xa_destroy(&sched->group_handles);
}

unsigned long
panthor_sched_empty_csgs_reclaim_pages_count(struct panthor_device *ptdev)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_am_sched_empty_csgs_reclaim_pages_count(ptdev);
#else
	return 0;
#endif
}

unsigned long
panthor_sched_empty_csgs_reclaim_priv_bos(struct panthor_device *ptdev,
					  unsigned int nr_to_scan,
					  unsigned long *remaining)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	return panthor_am_sched_empty_csgs_reclaim_priv_bos(ptdev, nr_to_scan, remaining);
#else
	return 0;
#endif
}

static int panthor_group_count_faults(struct panthor_scheduler *sched, struct panthor_group *group)
{
	int count = 0;
	unsigned long queue_events = group->fault_queues | group->fatal_queues;

	lockdep_assert_held(&sched->lock);

	for (size_t i = 0; i < group->queue_count; i++) {
		struct panthor_queue *queue;
		struct panthor_queue_event *evnt;

		if (!test_bit(i, &queue_events))
			continue;

		queue = group->queues[i];
		if (!queue)
			continue;

		list_for_each_entry(evnt, &queue->events, link)
			count++;
	}

	return count;
}

static void panthor_group_get_faults(struct panthor_scheduler *sched, struct panthor_group *group,
				     struct drm_panthor_queue_event *events, u32 count)
{
	int nr_events = 0;
	unsigned long queue_events = group->fault_queues | group->fatal_queues;

	lockdep_assert_held(&sched->lock);

	for (u32 i = 0; i < group->queue_count; i++) {
		struct panthor_queue *queue;
		struct panthor_queue_event *evnt, *tmp;

		if (!test_bit(i, &queue_events))
			continue;

		queue = group->queues[i];

		if (!queue)
			continue;

		list_for_each_entry_safe(evnt, tmp, &queue->events, link) {
			if (nr_events >= count)
				return;

			events[nr_events++] = evnt->event;
			list_del(&evnt->link);
			kfree(evnt);
		}

		/* In case of additional faults being generated between invocations
		 * of group_get state, there may not be enough space to drain
		 * events to the user provided buffer. In those cases, the queue
		 * should remain listed as faulted.
		 */
		if ((group->fault_queues & BIT(i)) && list_empty(&queue->events))
			group->fault_queues &= ~BIT(i);
	}
}


/**
 * panthor_group_get_state() - Get state of group.
 * @pfile: Panthor file.
 * @get_state: Object to store group state in.
 * @events: Array to output events to.
 * @count: Number of events that can be reported.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_group_get_state(struct panthor_file *pfile,
			    struct drm_panthor_group_get_state *get_state,
			    struct drm_panthor_queue_event *events, u32 count)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group __free(group_put) = NULL;

	group = group_from_handle(gpool, get_state->group_handle);
	if (!group)
		return -EINVAL;

	guard(mutex)(&sched->lock);

	if (group->timedout)
		get_state->state |= DRM_PANTHOR_GROUP_STATE_TIMEDOUT;

	if (group->vm_fault) {
		get_state->state |= DRM_PANTHOR_GROUP_STATE_FATAL_FAULT;
		get_state->exception_type = group->fault.exception_type;
		get_state->access_type = group->fault.access_type;
		get_state->source_id = group->fault.source_id;
		get_state->valid_address = group->fault.valid_address;
		get_state->address = group->fault.address;
	}

	if (group->innocent)
		get_state->state |= DRM_PANTHOR_GROUP_STATE_INNOCENT;

	if (group->dump_info)
		get_state->state |= DRM_PANTHOR_GROUP_STATE_DUMP_INFO;

	if (group->fatal_queues) {
		get_state->state |= DRM_PANTHOR_GROUP_STATE_QUEUE_FATAL;
		get_state->fatal_queues |= group->fatal_queues;
	}

	if (group->fault_queues) {
		get_state->state |= DRM_PANTHOR_GROUP_STATE_QUEUE_FAULT;
		get_state->fault_queues |= group->fault_queues;
	}

	const u32 fault_count = panthor_group_count_faults(sched, group);

	if (!count && !events) {
		get_state->faults.count = fault_count;
		get_state->faults.stride = sizeof(struct drm_panthor_queue_event);
		return 0;
	}

	panthor_group_get_faults(sched, group, events, min(get_state->faults.count, count));

	return 0;
}

/**
 * panthor_group_pool_create() - Create group pool.
 * @pfile: Panthor file.
 */
int panthor_group_pool_create(struct panthor_file *pfile)
{
	struct panthor_group_pool *gpool;
	int ret;

	gpool = kzalloc(sizeof(*gpool), GFP_KERNEL);
	if (!gpool)
		return -ENOMEM;

	ret = drm_vma_offset_add(pfile->ptdev->base.vma_offset_manager,
				 &gpool->glb_user_output_block_vma_node, 1);
	if (ret) {
		kfree(gpool);
		return ret;
	}

	xa_init(&gpool->xa);
	xa_init_flags(&gpool->id_xa, XA_FLAGS_ALLOC1);
	pfile->groups = gpool;

	gpool->pfile = pfile;

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	INIT_LIST_HEAD(&gpool->sync_upd_node);
#endif

	return 0;
}

/**
 * panthor_group_pool_destroy - Destroy group pool.
 * @pfile: Panthor file.
 */
void panthor_group_pool_destroy(struct panthor_file *pfile)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_group *group;
	unsigned long i;

	if (IS_ERR_OR_NULL(gpool))
		return;

	xa_for_each(&gpool->xa, i, group)
		panthor_group_destroy(pfile, i);

	drm_vma_offset_remove(pfile->ptdev->base.vma_offset_manager,
			      &gpool->glb_user_output_block_vma_node);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	/* Cancel/drain the kthread sync_upd item before detaching the pool. */
	panthor_group_pool_cancel_sync_update_work(gpool);
	panthor_group_pool_detach_from_file(gpool);
#else
	scoped_guard(mutex, &pfile->ptdev->scheduler->lock)
		pfile->groups = NULL;
#endif

	xa_destroy(&gpool->id_xa);
	xa_destroy(&gpool->xa);
	kfree(gpool);
}

/**
 * panthor_fdinfo_gather_group_mem_info() - Retrieve aggregate size of all private kernel BO's
 * belonging to all the groups owned by an open Panthor file
 * @pfile: File.
 * @stats: Memory statistics to be updated.
 *
 */
void
panthor_fdinfo_gather_group_mem_info(struct panthor_file *pfile,
				     struct drm_memory_stats *stats)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_group *group;
	unsigned long i;

	if (IS_ERR_OR_NULL(gpool))
		return;

	xa_lock(&gpool->xa);
	xa_for_each_marked(&gpool->xa, i, group, GROUP_REGISTERED) {
		stats->resident += group->fdinfo.kbo_sizes;
		if (group->csg_id >= 0)
			stats->active += group->fdinfo.kbo_sizes;
	}
	xa_unlock(&gpool->xa);
}

/**
 * sched_process_global_irq_locked() - Process the scheduling part of a global IRQ
 * @ptdev: Device.
 */
static void sched_process_global_irq_locked(struct panthor_device *ptdev)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_process_global_irq_locked(ptdev);
#else
	panthor_am_sched_process_global_irq_locked(ptdev);
#endif
}

/**
 * panthor_sched_process_fw_events() - Process FW events.
 * @sched: Scheduler instance.
 */
static void panthor_sched_process_fw_events(struct panthor_scheduler *sched)
{
	struct panthor_device *ptdev = sched->ptdev;
	u32 events;

	guard(mutex)(&sched->lock);

	events = atomic_xchg(&sched->fw_events, 0);

	if (!events)
		return;

	sched_process_csg_events(ptdev, events & ~JOB_INT_GLOBAL_IF);

	if (events & JOB_INT_GLOBAL_IF)
		sched_process_global_irq_locked(ptdev);
}

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
static void panthor_sched_process_group_tiler_oom(struct panthor_scheduler *sched)
{
	u32 i;

	for (i = 0; i < PANTHOR_GROUP_TILER_OOM_DRAIN_LIMIT; i++) {
		struct panthor_group *group;

		scoped_guard(spinlock_irqsave, &sched->interrupt_lock) {
			struct list_head *list = &sched->pending_group_tiler_oom_work;

			group = list_first_entry_or_null(list, typeof(*group), tiler_oom_node);
			if (!group)
				return;

			list_del_init(&group->tiler_oom_node);
		}

		panthor_am_group_process_tiler_oom(group);
		group_put(group);
	}

	guard(spinlock_irqsave)(&sched->interrupt_lock);

	if (!list_empty(&sched->pending_group_tiler_oom_work))
		panthor_sched_queue_kthread_work(sched, PANTHOR_SCHED_WORK_GROUP_TILER_OOM);
}

static void panthor_sched_process_group_pool_sync_update(struct panthor_scheduler *sched)
{
	u32 i;

	for (i = 0; i < PANTHOR_GROUP_POOL_SYNC_UPD_DRAIN_LIMIT; i++) {
		struct panthor_group_pool *gpool;
		struct panthor_file *pfile;

		scoped_guard(spinlock_irqsave, &sched->interrupt_lock) {
			struct list_head *list = &sched->pending_group_pool_sync_upd_work;

			gpool = list_first_entry_or_null(list, typeof(*gpool), sync_upd_node);
			if (!gpool)
				return;

			list_del_init(&gpool->sync_upd_node);
			pfile = gpool->pfile;
		}

		panthor_am_sync_update_now(pfile);
	}

	guard(spinlock_irqsave)(&sched->interrupt_lock);

	if (!list_empty(&sched->pending_group_pool_sync_upd_work))
		panthor_sched_queue_kthread_work(sched, PANTHOR_SCHED_WORK_GROUP_POOL_SYNC_UPDATE);
}
#endif

static int panthor_sched_kthread(void *data)
{
	struct panthor_scheduler *sched = data;

	while (atomic_read(&sched->kthread_running)) {
		int pending_work;

		wait_for_completion(&sched->kthread_signal);

		reinit_completion(&sched->kthread_signal);

		atomic_set(&sched->kthread_active, 1);
		pending_work = atomic_xchg(&sched->pending_kthread_work, 0);

		if (pending_work & PANTHOR_SCHED_WORK_TICK)
			panthor_sched_process_tick(sched);

		if (pending_work & PANTHOR_SCHED_WORK_FW_EVENTS)
			panthor_sched_process_fw_events(sched);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
		if (pending_work & PANTHOR_SCHED_WORK_GROUP_TILER_OOM)
			panthor_sched_process_group_tiler_oom(sched);

		if (pending_work & PANTHOR_SCHED_WORK_GROUP_POOL_SYNC_UPDATE)
			panthor_sched_process_group_pool_sync_update(sched);
#endif

		atomic_set(&sched->kthread_active, 0);
		wake_up_all(&sched->sched_waitqueue);
	}

	return 0;
}

/**
 * panthor_sched_init() - Initialize scheduler.
 * @ptdev: Device.
 */
int panthor_sched_init(struct panthor_device *ptdev)
{
	struct panthor_scheduler *sched;
	u32 gpu_as_count;
	int prio, ret;

	sched = drmm_kzalloc(&ptdev->base, sizeof(*sched), GFP_KERNEL);
	if (!sched)
		return -ENOMEM;

	/* We need at least one AS for the MCU and one for the GPU contexts. */
	if (ptdev->props->mmu_as_count < 2) {
		drm_err(&ptdev->base, "Not enough AS (%d, expected at least 2)",
			ptdev->props->mmu_as_count);
		return -EINVAL;
	}
	gpu_as_count = ptdev->props->mmu_as_count - 1;

	sched->ptdev = ptdev;
	sched->as_slot_count = gpu_as_count;
	panthor_sched_set_cs_slot_counts(sched);
	panthor_sched_set_csif_info(ptdev, sched);

	sched->csg_slots = drmm_kcalloc(&ptdev->base, sched->csg_slot_count,
					sizeof(*sched->csg_slots), GFP_KERNEL);
	if (!sched->csg_slots)
		return -ENOMEM;

	sched->last_tick = 0;
	sched->resched_target = U64_MAX;
	sched->tick_period = msecs_to_jiffies(SCHED_TICK_PERIOD_MS);
	sched->job_timeout = msecs_to_jiffies(JOB_TIMEOUT_MS);
	xa_init_flags(&sched->group_handles, XA_FLAGS_ALLOC1);
	init_rwsem(&sched->job_timeout_lock);
	timer_setup(&sched->tick_timer, panthor_sched_tick_timer, 0);
	spin_lock_init(&sched->interrupt_lock);
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	INIT_WORK(&sched->sync_upd_work, panthor_csf_sync_upd_work);
#endif
	init_completion(&sched->kthread_signal);
	init_waitqueue_head(&sched->sched_waitqueue);
	atomic_set(&sched->kthread_running, 1);
	atomic_set(&sched->kthread_active, 0);
	atomic_set(&sched->pending_kthread_work, 0);
	atomic_set(&sched->fw_events, 0);
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	INIT_LIST_HEAD(&sched->pending_group_tiler_oom_work);
	INIT_LIST_HEAD(&sched->pending_group_pool_sync_upd_work);
#endif

	ret = drmm_mutex_init(&ptdev->base, &sched->lock);
	if (ret)
		return ret;

	for (prio = PANTHOR_CSG_PRIORITY_COUNT - 1; prio >= 0; prio--) {
		INIT_LIST_HEAD(&sched->groups.runnable[prio]);
		INIT_LIST_HEAD(&sched->groups.running[prio]);
		INIT_LIST_HEAD(&sched->groups.idle[prio]);
	}
	INIT_LIST_HEAD(&sched->groups.waiting);

	ret = drmm_mutex_init(&ptdev->base, &sched->reset.lock);
	if (ret)
		return ret;

	INIT_LIST_HEAD(&sched->reset.stopped_groups);

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	/* sched->heap_alloc_wq will be used for heap chunk allocation on
	 * tiler OOM events, which means we can't use the same workqueue for
	 * the scheduler because works queued by the scheduler are in
	 * the dma-signalling path. Allocate a dedicated heap_alloc_wq to
	 * work around this limitation.
	 *
	 * FIXME: Ultimately, what we need is a failable/non-blocking GEM
	 * allocation path that we can call when a heap OOM is reported. The
	 * FW is smart enough to fall back on other methods if the kernel can't
	 * allocate memory, and fail the tiling job if none of these
	 * countermeasures worked.
	 *
	 * Set WQ_MEM_RECLAIM on sched->wq to unblock the situation when the
	 * system is running out of memory.
	 */
	sched->heap_alloc_wq = alloc_workqueue("panthor-heap-alloc", WQ_UNBOUND, 0);
#endif
	sched->wq = alloc_workqueue("panthor-csf-sched", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	if (!sched->wq) {
#else
	if (!sched->wq || !sched->heap_alloc_wq) {
#endif
		panthor_sched_fini(&ptdev->base, sched);
		drm_err(&ptdev->base, "Failed to allocate the workqueues");
		return -ENOMEM;
	}

	ret = panthor_sched_csg_mm_init(ptdev, sched);
	if (ret) {
		panthor_sched_fini(&ptdev->base, sched);
		return ret;
	}

	sched->kthread = kthread_run(panthor_sched_kthread, sched, "panthor-sched");
	if (IS_ERR(sched->kthread)) {
		ret = PTR_ERR(sched->kthread);
		sched->kthread = NULL;
		panthor_sched_fini(&ptdev->base, sched);
		drm_err(&ptdev->base, "Failed to create the scheduler kthread");
		return ret;
	}

	ret = drmm_add_action_or_reset(&ptdev->base, panthor_sched_fini, sched);
	if (ret)
		return ret;

	ptdev->scheduler = sched;
	return 0;
}

/**
 * panthor_job_vm() - Get VM from job.
 * @sched_job: Job to get VM from.
 */
struct panthor_vm *panthor_job_vm(struct drm_sched_job *sched_job)
{
	struct panthor_job *job = container_of(sched_job, struct panthor_job, base);

	return job->group->vm;
}

/**
 * panthor_job_create() - Create job for group.
 * @pfile: Panthor file.
 * @group_handle: Group handle to create job for.
 * @qsubmit: Arguments used for job submission info.
 * @drm_client_id: drm_file.client_id submitting the job
 */
struct drm_sched_job *
panthor_job_create(struct panthor_file *pfile,
		   u32 group_handle,
		   const struct drm_panthor_queue_submit *qsubmit,
		   u64 drm_client_id)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_job *job;
	u32 credits;
	int ret;

	if (qsubmit->pad)
		return ERR_PTR(-EINVAL);

	/* If stream_addr is zero, so stream_size should be. */
	if ((qsubmit->stream_size == 0) != (qsubmit->stream_addr == 0))
		return ERR_PTR(-EINVAL);

	/* Make sure the address is aligned on 64-byte (cacheline) and the size is
	 * aligned on 8-byte (instruction size).
	 */
	if ((qsubmit->stream_addr & 63) || (qsubmit->stream_size & 7))
		return ERR_PTR(-EINVAL);

	/* bits 24:30 must be zero. */
	if (qsubmit->latest_flush & GENMASK(30, 24))
		return ERR_PTR(-EINVAL);

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return ERR_PTR(-ENOMEM);

	kref_init(&job->refcount);
	job->queue_idx = qsubmit->queue_index;
	job->call_info.size = qsubmit->stream_size;
	job->call_info.start = qsubmit->stream_addr;
	job->call_info.latest_flush = qsubmit->latest_flush;
	INIT_LIST_HEAD(&job->node);

	job->group = group_from_handle(gpool, group_handle);
	if (!job->group) {
		ret = -EINVAL;
		goto err_put_job;
	}

	if (!group_can_run(job->group)) {
		ret = -EINVAL;
		goto err_put_job;
	}

	if (job->group->user_submit) {
		ret = -EINVAL;
		goto err_put_job;
	}

	if (job->queue_idx >= job->group->queue_count ||
	    !job->group->queues[job->queue_idx]) {
		ret = -EINVAL;
		goto err_put_job;
	}

	/* Empty command streams don't need a fence, they'll pick the one from
	 * the previously submitted job.
	 */
	if (job->call_info.size) {
		job->done_fence = kzalloc(sizeof(*job->done_fence), GFP_KERNEL);
		if (!job->done_fence) {
			ret = -ENOMEM;
			goto err_put_job;
		}
	}

	job->profiling.mask = pfile->ptdev->profile_mask;
	credits = calc_job_credits(job->profiling.mask);
	if (credits == 0) {
		ret = -EINVAL;
		goto err_put_job;
	}

	ret = drm_sched_job_init(&job->base,
				 &job->group->queues[job->queue_idx]->entity,
				 credits, job->group, drm_client_id);
	if (ret)
		goto err_put_job;

	return &job->base;

err_put_job:
	panthor_job_put(&job->base);
	return ERR_PTR(ret);
}

/**
 * panthor_job_update_resvs() - Update reservation objects that were
 *                              previously prepared.
 * @exec: drm_exec context used to update resv objects.
 * @sched_job: The job to update resvs on.
 */
void panthor_job_update_resvs(struct drm_exec *exec, struct drm_sched_job *sched_job)
{
	struct panthor_job *job = container_of(sched_job, struct panthor_job, base);

	panthor_vm_update_resvs(job->group->vm, exec, &sched_job->s_fence->finished,
				DMA_RESV_USAGE_BOOKKEEP, DMA_RESV_USAGE_BOOKKEEP);
}
#ifdef CONFIG_DEBUG_FS

static int panthor_job_timeout_ms_get(void *data, u64 *val)
{
	struct panthor_device *ptdev = data;
	struct panthor_scheduler *sched = ptdev->scheduler;

	*val = jiffies_to_msecs(sched->job_timeout);

	return 0;
}

static int panthor_job_timeout_ms_set(void *data, u64 val)
{
	struct panthor_device *ptdev = data;
	struct panthor_scheduler *sched = ptdev->scheduler;

	if (!val)
		return -EINVAL;

	down_write(&sched->job_timeout_lock);
	sched->job_timeout = msecs_to_jiffies(val);
	up_write(&sched->job_timeout_lock);

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(panthor_job_timeout_ms_fops,
			 panthor_job_timeout_ms_get,
			 panthor_job_timeout_ms_set,
			 "%llu\n");

void panthor_sched_debugfs_init(struct drm_minor *minor)
{
	debugfs_create_file("job_timeout_ms", 0644, minor->debugfs_root,
				minor->dev, &panthor_job_timeout_ms_fops);
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_am_sched_debugfs_init(minor);
#endif
}
#endif /* CONFIG_DEBUG_FS */

void panthor_sched_prepare_for_vm_destruction(struct panthor_device *ptdev,
					      struct list_head *vm_groups_list)
{
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_csf_sched_prepare_for_vm_destruction(ptdev);
#else
	panthor_am_sched_prepare_for_vm_destruction(ptdev, vm_groups_list);
#endif
}

void panthor_sched_dump_vm_group_gpuq(struct panthor_device *ptdev, struct panthor_vm *vm)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_am_sched_dump_vm_group_gpuq(ptdev, vm);
#endif
}

void panthor_sched_signal_groups(struct panthor_device *ptdev, struct panthor_vm *vm)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_am_sched_signal_groups(ptdev, vm);
#endif
}

void panthor_sched_handle_protm_fault(struct panthor_device *ptdev)
{
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	panthor_am_sched_handle_protm_fault(ptdev);
#else
	panthor_csf_sched_handle_protm_fault(ptdev);
#endif
}
