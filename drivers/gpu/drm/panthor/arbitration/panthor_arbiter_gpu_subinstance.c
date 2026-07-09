// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

/*
 * Part of the Mali reference arbiter
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "panthor_arbitration.h"

#include "panthor_arbiter_gpu_subinstance.h"
#include "panthor_arbiter_internal.h"
#include "panthor_arbiter_scheduler.h"

#define DEFAULT_GSI_ID 0

#ifdef CONFIG_DRM_PANTHOR_ARBITRATION_YIELD_TIMEOUT_MS
#define YIELD_TIMEOUT_MS CONFIG_DRM_PANTHOR_ARBITRATION_YIELD_TIMEOUT_MS
#else
#define YIELD_TIMEOUT_MS			1000
#endif

static int yield_timeout = YIELD_TIMEOUT_MS;
module_param(yield_timeout, int, 0644);
MODULE_PARM_DESC(yield_timeout,
		 "Max time in ms for VM to stop before GPU lost handling is invoked");

/**
 * enum panthor_arb_gsi_state - gpu-subinstance states
 * @GSI_STATE_STARTING: A gpu-subinstance start request is in progress
 * @GSI_STATE_STARTED: The gpu-subinstance is started
 * @GSI_STATE_STOPPING: A gpu-subinstance stop request is in progress
 * @GSI_STATE_STOPPED: The gpu-subinstance is stopped
 *
 * Definition of the possible arbiter's states
 */
enum panthor_arb_gsi_state {
	GSI_STATE_STARTING,
	GSI_STATE_STARTED,
	GSI_STATE_STOPPING,
	GSI_STATE_STOPPED
};

/**
 * enum panthor_arbiter_sched_type - types of schedulers
 * @PANTHOR_ARBITER_SCHED_ROUND_ROBIN: Round robin scheduler
 * @PANTHOR_ARBITER_SCHED_MAX: Maximum valid index.
 *
 * Different type of scheduling logics.
 */
enum panthor_arbiter_sched_type {
	PANTHOR_ARBITER_SCHED_ROUND_ROBIN,
	PANTHOR_ARBITER_SCHED_MAX,
};

struct panthor_arbiter_sched_funcs {
	void *(*create)(struct device *dev, void *gsi_ptr, u32 gsi_idx,
			struct panthor_arb_gsi_cb gsi_cb, struct panthor_arb *arb_hndl,
			struct panthor_arb_gsi_sched_cb gsi_sched_cb,
			struct panthor_arb_gsi_sched_ops *sched_ops);
	void (*destroy)(void *sched_ptr);
};

static struct panthor_arbiter_sched_funcs sched_func_arr[PANTHOR_ARBITER_SCHED_MAX] = {
	{ panthor_arbiter_sched_create_rr, panthor_arbiter_sched_destroy_rr }
};

/**
 * struct panthor_arb_gpu_subinstance - Arbiter representation of a gpu-subinstance
 * @dev: Device for arbiter (only single Arbiter device supported).
 * @gsi_idx: gpu-subinstance index within its Resource Group
 * @gsi_flags: gpu-subinstance configuration set by arbiter-core
 * @vm_assign_if: VM assign interfaces
 * @arb_hndl: Arbiter private data handler for callback functions
 * @gsi_cb: Callback functions for gpu-subinstance
 * @sched_ptr: Scheduler which schedules the VMs on the gpu subinstance
 * @sched_ops: scheduler operations to schedule the VM requests,
 *             these are invoked from the gpu-subinstance to schedule
 *             the GPU requests on that gpu-subinstance from the VMs.
 * @gsi_yield_timer: A timer to issue gpu-lost when VM failed to stop within a given yield time.
 * @gsi_yield_timer_wq: A workqueue to run yield timeout handler.
 * @gsi_yield_timeout_work: A work struct for gsi_yield_timer_wq.
 * @vm_request_count: Number of VM requesting GSI.
 * @active_vm: Currently assigned active VM.
 * @last_utilization_report: Time of last utilization report.
 * @last_grant_timestamp: Time at which the last gpu grant happened for any VM.
 * @last_stop_timestamp: Time at which stop is issued .
 * @gpu_active_sum: Running total of active time since last report.
 * @gpu_stopping_sum: Running total of switching time since last report.
 * @is_vm_stopping: TRUE if GSI is waiting for VM to stop.
 * @vm_stop_wait: Wait queue for blocking the calling thread whilst the active set AW
 *                for the GSI is stopped.
 * @vm_stopped: Variable to let gsi_vm_stop_wait know that the VM it is waiting on
 *              has now stopped.
 * @gsi_state: Current gpu-subinstance state
 * @curr_gpu_freq: Store the current frequency on which the GPU is running
 */
struct panthor_arb_gpu_subinstance {
	struct device *dev;
	u32 gsi_idx;
	u32 gsi_flags;
	/* Assign interface */
	struct vm_assign_interface vm_assign_if;
	/* Callbacks */
	struct panthor_arb *arb_hndl;
	struct panthor_arb_gsi_cb gsi_cb;
	/* Scheduling */
	void *sched_ptr;
	struct panthor_arb_gsi_sched_ops sched_ops;
	/* Yield timer */
	struct hrtimer gsi_yield_timer;
	struct workqueue_struct *gsi_yield_timer_wq;
	struct delayed_work gsi_yield_timeout_work;

	/** @epoch: Current Grant-yeild generation */
	u32 epoch;

	/** @yield_timeout_epoch: Generation the yield_timeout_work belongs to */
	u32 yield_timeout_epoch;

	/* VM count */
	int vm_request_count;
	struct panthor_arb_priv_data *active_vm;

	/** @single_vm_no_stop: TRUE if request_timeout elapsed and gpu stop not issued. */
	bool single_vm_no_stop;

	/** @yield_idle_sent: TRUE if yield idle was sent to active VM. */
	bool yield_idle_sent;

	/** @force_stop: TRUE if handle_gpu_stop is triggered from panthor_arbiter_gsi_stop() */
	bool force_stop;

	/* Utilization */
	ktime_t last_utilization_report;
	ktime_t last_grant_timestamp;
	ktime_t last_stop_timestamp;
	u64 gpu_active_sum;
	u64 gpu_stopping_sum;
	bool is_vm_stopping;

	/* synchronous vm stop */
	wait_queue_head_t vm_stop_wait;
	bool vm_stopped;

	enum panthor_arb_gsi_state gsi_state;
	/* dvfs */
	u32 curr_gpu_freq;
};

/* Forward declaration */
static int handle_gpu_lost(struct panthor_arb_gpu_subinstance *gsi_ptr);
static int handle_unassign_vm(struct panthor_arb_gpu_subinstance *gsi_ptr);

static bool is_yield_now_enabled(void)
{
	return panthor_arbitration_yield_now_enabled();
}

/**
 * gsi_timer_cb() - Called when timer fires as ISR
 * @timer: timer data
 *
 * Queues a workqueue item to handle the event
 *
 * Return: enum hrtimer_restart, which tells status of the timer.
 */
static enum hrtimer_restart gsi_timer_cb(struct hrtimer *timer)
{
	struct panthor_arb_gpu_subinstance *gsi_ptr;

	gsi_ptr = container_of(timer, struct panthor_arb_gpu_subinstance, gsi_yield_timer);

	dev_err(gsi_ptr->dev, "GSI#%u: Yield timer expired.\n", gsi_ptr->gsi_idx);
	queue_delayed_work(gsi_ptr->gsi_yield_timer_wq, &gsi_ptr->gsi_yield_timeout_work, 0);

	return HRTIMER_NORESTART;
}

/**
 * timeout_work() - Called when timer expires
 * @data: Used to obtain GPU subinstance data
 *
 * Handles the timeout case when VM fails to stop using GPU
 */
static void timeout_work(struct work_struct *data)
{
	struct panthor_arb_gpu_subinstance *gsi_ptr;
	struct panthor_arb_priv_data *vm;
	struct delayed_work *dw;
	bool gsi_stopping;

	if (WARN_ON(!data))
		return;

	dw = container_of(data, struct delayed_work, work);
	gsi_ptr = container_of(dw, struct panthor_arb_gpu_subinstance, gsi_yield_timeout_work);

	gsi_ptr->gsi_cb.cb_lock(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	if (gsi_ptr->epoch != gsi_ptr->yield_timeout_epoch)
		goto unlock_out;

	vm = gsi_ptr->active_vm;

	if (!vm) {
		dev_warn(gsi_ptr->dev, "GSI#%u: No active VM for timeout work.\n",
			 gsi_ptr->gsi_idx);
		goto unlock_out;
	}

	gsi_stopping = gsi_ptr->gsi_state == GSI_STATE_STOPPING;

	dev_err(gsi_ptr->dev, "GSI#%u: GPU in VM%u took too long to yield.\n", gsi_ptr->gsi_idx,
		vm->info.id);

	if (gsi_stopping || gsi_ptr->vm_request_count != 1) {
		int err = handle_gpu_lost(gsi_ptr);

		if (!err) {
			/* Kick scheduler to reassign next VM */
			if (!gsi_stopping && !gsi_ptr->force_stop)
				gsi_ptr->sched_ops.sched_start(gsi_ptr->sched_ptr);
			else {
				gsi_ptr->vm_stopped = true;
				wake_up(&gsi_ptr->vm_stop_wait);
			}
		}
	} else
		dev_dbg(gsi_ptr->dev, "GPU time is up but no VMs waiting.\n");

unlock_out:
	gsi_ptr->gsi_cb.cb_unlock(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);
}

static int send_yield_idle(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	struct vm_assign_ops *ops = gsi_ptr->vm_assign_if.ops;

	if (!ops) {
		dev_err(gsi_ptr->dev, "GSI#%u: VM assign interface not available.\n",
			gsi_ptr->gsi_idx);
		return -EPERM;
	}

	if (is_yield_now_enabled() && ops->yield_idle) {
		int ret = 0;

		/*
		 * No other VM requesting access to the GPU, we can skip sending
		 * YIELD_IDLE.
		 */
		if (gsi_ptr->vm_request_count <= 1)
			return 0;

		/* Skip sending yield_idle if already sent previously */
		if (gsi_ptr->yield_idle_sent)
			return 0;

		ret = ops->yield_idle(gsi_ptr->vm_assign_if.dev);
		if (ret) {
			dev_err(gsi_ptr->dev, "GSI#%u: Failed to send yield idle\n",
				gsi_ptr->gsi_idx);
			return ret;
		}

		gsi_ptr->yield_idle_sent = true;
	}

	return 0;
}

static int handle_gpu_stop(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	struct panthor_arb_priv_data *arb_vm = gsi_ptr->active_vm;
	ktime_t now;

	if (!arb_vm) {
		dev_warn(gsi_ptr->dev, "GSI#%u: GPU_STOP cannot be issued without an active VM.\n",
			 gsi_ptr->gsi_idx);
		return -EINVAL;
	}

	if (!arb_vm->vm) {
		dev_warn(gsi_ptr->dev, "GSI#%u: Private VM data not available.\n",
			 gsi_ptr->gsi_idx);
		return -EINVAL;
	}
	dev_dbg(gsi_ptr->dev, "GSI#%u: Issuing GPU_STOP for VM %u.\n", gsi_ptr->gsi_idx,
		arb_vm->info.id);

	if (gsi_ptr->vm_request_count == 1 && !gsi_ptr->force_stop) {
		gsi_ptr->single_vm_no_stop = true;
		return 0;
	}

	now = ktime_get();
	gsi_ptr->gpu_active_sum += ktime_to_ns(ktime_sub(now, gsi_ptr->last_grant_timestamp));
	gsi_ptr->last_stop_timestamp = now;
	gsi_ptr->is_vm_stopping = true;

	/* Record the generation the yield_timeout_work belongs to */
	gsi_ptr->yield_timeout_epoch = gsi_ptr->epoch;

	/* Start yield timer */
	hrtimer_start(&gsi_ptr->gsi_yield_timer, ms_to_ktime(yield_timeout), HRTIMER_MODE_REL);

	arb_vm->info.ops.gpu_stop(arb_vm->vm, gsi_ptr->gsi_idx);
	return 0;
}

static int handle_gpu_lost(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	struct panthor_arb_priv_data *arb_vm = gsi_ptr->active_vm;
	int ret;

	if (!arb_vm) {
		dev_warn(gsi_ptr->dev, "GSI#%u: GPU_LOST cannot be issued without an active VM.\n",
			 gsi_ptr->gsi_idx);
		return -EINVAL;
	}

	if (!arb_vm->vm) {
		dev_warn(gsi_ptr->dev, "GSI#%u: Private VM data not available.\n",
			 gsi_ptr->gsi_idx);
		return -EINVAL;
	}
	dev_err(gsi_ptr->dev, "GSI#%u: Issuing GPU_LOST for VM %u.\n", gsi_ptr->gsi_idx,
		arb_vm->info.id);

	ret = handle_unassign_vm(gsi_ptr);
	if (ret)
		return ret;

	arb_vm->gpu_lost = true;

	arb_vm->info.ops.gpu_lost(arb_vm->vm, gsi_ptr->gsi_idx);

	if (gsi_ptr->vm_request_count == 0)
		dev_dbg(gsi_ptr->dev, "VM count already at 0 for GPU_LOST\n");
	else {
		gsi_ptr->vm_request_count--;
		if (gsi_ptr->vm_request_count == 0) {
			gsi_ptr->gsi_cb.cb_idle(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);
			if (gsi_ptr->is_vm_stopping) {
				gsi_ptr->gpu_stopping_sum += ktime_to_ns(
					ktime_sub(ktime_get(), gsi_ptr->last_stop_timestamp));
				gsi_ptr->is_vm_stopping = false;
			}
		}
	}

	return 0;
}

static int handle_unassign_vm(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	struct vm_assign_ops *ops;

	ops = gsi_ptr->vm_assign_if.ops;

	if (!ops) {
		dev_err(gsi_ptr->dev, "GSI#%u: VM assign interface not available.\n",
			gsi_ptr->gsi_idx);
		return -EPERM;
	}

	gsi_ptr->active_vm = NULL;
	dev_dbg(gsi_ptr->dev, "GSI#%u: Handling VM unassign.\n", gsi_ptr->gsi_idx);

	gsi_ptr->single_vm_no_stop = false;
	gsi_ptr->yield_idle_sent = false;

	return ops->unassign_vm(gsi_ptr->vm_assign_if.dev);
}

static int handle_grant_gpu(struct panthor_arb_gpu_subinstance *gsi_ptr,
			    struct panthor_arb_priv_data *arb_vm)
{
	struct vm_assign_ops *ops;
	ktime_t now;
	int ret;

	ops = gsi_ptr->vm_assign_if.ops;

	if (!ops) {
		dev_err(gsi_ptr->dev, "GSI#%u: VM assign interface not available.\n",
			gsi_ptr->gsi_idx);
		return -EPERM;
	}

	if (gsi_ptr->gsi_flags & (1 << GSI_FLAG_SLICE_ASSIGNED)) {
		ops->assign_vm(gsi_ptr->vm_assign_if.dev, arb_vm->info.id);
	} else {
		dev_err(gsi_ptr->dev, "slice not assigned to GSI-#%d", gsi_ptr->gsi_idx);
		return -EFAULT;
	}

	ret = send_yield_idle(gsi_ptr);
	if (ret)
		return ret;

	now = ktime_get();
	if (gsi_ptr->is_vm_stopping) {
		gsi_ptr->gpu_stopping_sum +=
			ktime_to_ns(ktime_sub(now, gsi_ptr->last_stop_timestamp));
		gsi_ptr->is_vm_stopping = false;
	}

	gsi_ptr->last_grant_timestamp = now;

	dev_dbg(gsi_ptr->dev, "GSI#%u: Handled gpu grant for VM%u.\n", gsi_ptr->gsi_idx,
		arb_vm->info.id);
	gsi_ptr->epoch++;
	gsi_ptr->active_vm = arb_vm;
	return 0;
}

static int handle_get_assigned_vm(struct panthor_arb_gpu_subinstance *gsi_ptr, int32_t *vm_id)
{
	struct vm_assign_ops *ops;

	ops = gsi_ptr->vm_assign_if.ops;

	if (!ops || !ops->get_assigned_vm) {
		dev_err(gsi_ptr->dev, "GSI#%u: VM assign interface not available.\n",
			gsi_ptr->gsi_idx);
		return -EPERM;
	}
	return ops->get_assigned_vm(gsi_ptr->vm_assign_if.dev, vm_id);
}

static bool handle_gpu_remove_vm(struct panthor_arb_priv_data *rem_vm,
				 struct panthor_arb_gpu_subinstance *gsi_ptr, bool req_again)
{
	bool requested = false;
	int32_t aw_id = 0;
	int err;
	bool gsi_stopping = gsi_ptr->gsi_state == GSI_STATE_STOPPING || gsi_ptr->force_stop;

	if (gsi_ptr->active_vm == rem_vm) {
		gsi_ptr->epoch++;
		hrtimer_cancel(&gsi_ptr->gsi_yield_timer);
		cancel_delayed_work(&gsi_ptr->gsi_yield_timeout_work);
	}

	if (req_again && gsi_ptr->active_vm != rem_vm && list_empty(&rem_vm->entry)) {
		/* enable slice for the first VM request */
		if (gsi_ptr->vm_request_count == 0)
			gsi_ptr->gsi_cb.cb_active(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

		gsi_ptr->vm_request_count++;
	}

	if (gsi_ptr->vm_request_count == 0)
		dev_dbg(gsi_ptr->dev, "gsi-remove-vm: active VM count is already 0!\n");
	else if (!req_again && !rem_vm->gpu_lost) {
		gsi_ptr->vm_request_count--;
		if (gsi_ptr->vm_request_count == 0) {
			gsi_ptr->gsi_cb.cb_idle(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);
			if (gsi_ptr->is_vm_stopping) {
				gsi_ptr->gpu_stopping_sum += ktime_to_ns(
					ktime_sub(ktime_get(), gsi_ptr->last_stop_timestamp));
				gsi_ptr->is_vm_stopping = false;
			}
		}
	}

	requested = gsi_ptr->sched_ops.sched_remove_vm(gsi_ptr->sched_ptr, rem_vm, req_again,
						       gsi_stopping);

	/*
	 * If active_vm is NULL, this can mean arbiter is restarted.
	 * The VM to be removed might be running on current gpu-subinstance.
	 * In sush case, check vm_id of assigned VM with assign interface
	 * and do soft-stop.
	 */
	if (gsi_ptr->active_vm == NULL) {
		err = handle_get_assigned_vm(gsi_ptr, &aw_id);
		if (unlikely(err)) {
			dev_err(gsi_ptr->dev, "GSI#%u: get assigned VM failed. (err = %d)\n",
				gsi_ptr->gsi_idx, err);
			/* Returning 0 for now. */
			goto next;
		}

		dev_dbg(gsi_ptr->dev, "gsi-remove-vm: Assigned VM-id = %d", aw_id);

		/* Stop VM when aw_id is valid and matches to vm_id of rem_vm */
		if (aw_id != VM_UNASSIGNED && rem_vm->info.id == (uint32_t)aw_id) {
			dev_dbg(gsi_ptr->dev,
				"gsi-remove-vm: VM-#%d is an active VM, stopping it from GSI-#%d",
				rem_vm->info.id, gsi_ptr->gsi_idx);
			gsi_ptr->active_vm = rem_vm;
			handle_gpu_stop(gsi_ptr);
		}
	}

next:
	return requested;
}

static struct panthor_arb_priv_data *
handle_get_active_vm(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	return gsi_ptr->active_vm;
}

bool panthor_arbiter_gsi_remove_vm(struct panthor_arb_gpu_subinstance *gsi_ptr,
				struct panthor_arb_priv_data *rem_vm)
{
	bool requested = false;

	if (WARN_ON(!gsi_ptr))
		return false;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	dev_dbg(gsi_ptr->dev, "gsi-remove-vm: VM-#%d from GSI-#%d", rem_vm->info.id,
		gsi_ptr->gsi_idx);

	requested = handle_gpu_remove_vm(rem_vm, gsi_ptr, false);

	return requested;
}

void panthor_arbiter_gsi_gpu_stopped(struct panthor_arb_priv_data *arb_vm,
				  struct panthor_arb_gpu_subinstance *gsi_ptr, bool req_again)
{
	bool gsi_stopping = gsi_ptr->gsi_state == GSI_STATE_STOPPING;

	if (WARN_ON(!arb_vm) || WARN_ON(!gsi_ptr))
		return;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	/* Could be that VM didn't stop in time so reset this flag. */

	dev_dbg(gsi_ptr->dev, "gsi-stopped-vm: GSI stopping, removing VM-#%d from GSI-#%d",
		arb_vm->info.id, gsi_ptr->gsi_idx);

	handle_gpu_remove_vm(arb_vm, gsi_ptr, req_again);
	/* Wake up the slice assignment thread */
	if (gsi_stopping) {
		gsi_ptr->vm_stopped = true;
		wake_up(&gsi_ptr->vm_stop_wait);
	}
}

void panthor_arbiter_gsi_gpu_request(struct panthor_arb_priv_data *arb_vm,
				  struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	bool gsi_stopping = gsi_ptr->gsi_state == GSI_STATE_STOPPING || gsi_ptr->force_stop;
	bool ret = false;

	if (WARN_ON(!arb_vm) || WARN_ON(!gsi_ptr))
		return;

	dev_dbg(gsi_ptr->dev, "GSI#%u: GPU Request received for VM%u.\n", gsi_ptr->gsi_idx,
		arb_vm->info.id);

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	ret = gsi_ptr->sched_ops.sched_add_vm(gsi_ptr->sched_ptr, arb_vm, gsi_stopping);
	if (ret) {
		/* enable slice for the first VM request */
		if (gsi_ptr->vm_request_count == 0)
			gsi_ptr->gsi_cb.cb_active(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

		gsi_ptr->vm_request_count++;

		/*
		 * Send yield_idle to the active VM if it was not done so
		 * previously.
		 */
		if (gsi_ptr->active_vm)
			send_yield_idle(gsi_ptr);

		/*
		 * It might be the case that the active VM was due to be stopped
		 * but since there were no other VMs waiting to run, the VM was
		 * allowed to proceed. Now there is a VM requesting the GPU, we
		 * should ask the active VM to stop and yield the GPU.
		 */
		if (gsi_ptr->single_vm_no_stop)
			handle_gpu_stop(gsi_ptr);

		if (!gsi_ptr->force_stop)
			gsi_ptr->sched_ops.sched_start(gsi_ptr->sched_ptr);
	}
}

/*
 * Shift used for dvfs.time busy/idle units of (1 << 8) ns
 * This gives a maximum period between utilization reports of 2^(32+8) ns
 * Exceeding this will cause overflow
 */
#define ARBITER_TIME_SHIFT 8

void panthor_arbiter_gsi_get_utilisation(struct panthor_arb_gpu_subinstance *gsi_ptr,
					 u32 *gsi_busytime, u32 *gsi_totaltime)
{
	ktime_t now;
	u64 time_since_last_report, time_since_last_grant_transition,
		time_since_last_stop_transition;

	if (WARN_ON(!gsi_ptr))
		return;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	now = ktime_get();
	time_since_last_report = ktime_to_ns(ktime_sub(now, gsi_ptr->last_utilization_report));
	time_since_last_grant_transition =
		ktime_to_ns(ktime_sub(now, gsi_ptr->last_grant_timestamp));
	time_since_last_stop_transition = ktime_to_ns(ktime_sub(now, gsi_ptr->last_stop_timestamp));

	if (gsi_ptr->is_vm_stopping)
		gsi_ptr->gpu_stopping_sum += time_since_last_stop_transition;
	else if (gsi_ptr->active_vm)
		gsi_ptr->gpu_active_sum += time_since_last_grant_transition;

	/* Set GPU time and log utilization info */
	*gsi_busytime = gsi_ptr->gpu_active_sum >> ARBITER_TIME_SHIFT;
	*gsi_totaltime = (time_since_last_report - gsi_ptr->gpu_stopping_sum) >> ARBITER_TIME_SHIFT;

	/* Reset counters for next time */
	now = ktime_get();
	gsi_ptr->gpu_active_sum = 0;
	gsi_ptr->gpu_stopping_sum = 0;
	gsi_ptr->last_grant_timestamp = now;
	gsi_ptr->last_stop_timestamp = now;
	gsi_ptr->last_utilization_report = now;
}

void panthor_arbiter_gsi_flag_set(struct panthor_arb_gpu_subinstance *gsi_ptr,
			       enum panthor_arb_gsi_flags flag)
{
	if (WARN_ON(!gsi_ptr))
		return;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	if (flag >= GSI_FLAG_MAX) {
		dev_warn_once(gsi_ptr->dev, "GSI#%u: Invalid set flag %u\n", gsi_ptr->gsi_idx,
			      flag);
		return;
	}

	gsi_ptr->gsi_flags |= (u32)(1 << flag);

	dev_dbg(gsi_ptr->dev, "GSI#%u: Set flag %u (Mask: %x).\n", gsi_ptr->gsi_idx, flag,
		gsi_ptr->gsi_flags);
}

void panthor_arbiter_gsi_flag_clear(struct panthor_arb_gpu_subinstance *gsi_ptr,
				 enum panthor_arb_gsi_flags flag)
{
	if (WARN_ON(!gsi_ptr))
		return;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	if (flag >= GSI_FLAG_MAX) {
		dev_warn_once(gsi_ptr->dev, "GSI#%u: Invalid clear flag %u\n", gsi_ptr->gsi_idx,
			      flag);
		return;
	}
	gsi_ptr->gsi_flags &= ~(u32)(1 << flag);

	dev_dbg(gsi_ptr->dev, "GSI#%u: Clear flag %u (Mask: %x).\n", gsi_ptr->gsi_idx, flag,
		gsi_ptr->gsi_flags);
}

int panthor_arbiter_gsi_register_assign_if(struct panthor_arb_gpu_subinstance *gsi_ptr,
					struct vm_assign_interface vm_assign)
{
	if (WARN_ON(!gsi_ptr))
		return -EINVAL;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	if (unlikely(gsi_ptr->vm_assign_if.ops)) {
		dev_warn(gsi_ptr->dev, "VM assign interface already registered\n");
		return -EFAULT;
	}

	/* register VM Assign interface */
	gsi_ptr->vm_assign_if = vm_assign;
	return 0;
}

void panthor_arbiter_gsi_unregister_assign_if(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	if (WARN_ON(!gsi_ptr))
		return;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	if (unlikely(!gsi_ptr->vm_assign_if.ops)) {
		dev_warn(gsi_ptr->dev, "VM assign interface already registered\n");
		return;
	}

	/* unregister VM Assign interface */
	gsi_ptr->vm_assign_if.if_id = DEFAULT_GSI_ID;
	gsi_ptr->vm_assign_if.dev = NULL;
	gsi_ptr->vm_assign_if.ops = NULL;
}

void panthor_arbiter_gsi_start(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	if (WARN_ON(!gsi_ptr))
		return;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	if (gsi_ptr->gsi_state != GSI_STATE_STOPPED) {
		dev_err(gsi_ptr->dev, "GPU subinstance is in invalid state %d", gsi_ptr->gsi_state);
		return;
	}
	dev_dbg(gsi_ptr->dev, "GSI#%u: starting\n", gsi_ptr->gsi_idx);
	gsi_ptr->force_stop = false;
	gsi_ptr->gsi_state = GSI_STATE_STARTING;
	gsi_ptr->sched_ops.sched_start(gsi_ptr->sched_ptr);
	gsi_ptr->gsi_state = GSI_STATE_STARTED;
}

void panthor_arbiter_gsi_stop(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	int ret;
	int32_t aw_id = 0;

	if (WARN_ON(!gsi_ptr))
		return;

	/* Check if lock is held */
	gsi_ptr->gsi_cb.cb_lock_assert_held(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);

	if (gsi_ptr->gsi_state != GSI_STATE_STARTED) {
		dev_err(gsi_ptr->dev, "GPU subinstance is in invalid state %d", gsi_ptr->gsi_state);
		return;
	}

	dev_dbg(gsi_ptr->dev, "GSI#%u: stopping\n", gsi_ptr->gsi_idx);
	gsi_ptr->gsi_state = GSI_STATE_STOPPING;

	if (gsi_ptr->active_vm) {
		gsi_ptr->force_stop = true;
		gsi_ptr->sched_ops.sched_stop(gsi_ptr->sched_ptr);

		gsi_ptr->vm_stopped = false;

		/* Wait for the gsi_ptr to be relinquished */
		gsi_ptr->gsi_cb.cb_unlock(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);
		wait_event(gsi_ptr->vm_stop_wait, gsi_ptr->vm_stopped);
		gsi_ptr->gsi_cb.cb_lock(gsi_ptr->arb_hndl, gsi_ptr->gsi_idx);
	}

	/* De-assign VM if it hasn't been done during gpu_stopped(). */
	ret = handle_get_assigned_vm(gsi_ptr, &aw_id);
	if (ret) {
		dev_err(gsi_ptr->dev, "P%u: Failed to get assigned AW. (err = %d)\n",
			gsi_ptr->gsi_idx, ret);
		goto exit;
	}

	if (aw_id != VM_UNASSIGNED) {
		ret = handle_unassign_vm(gsi_ptr);
		if (ret)
			dev_err(gsi_ptr->dev, "P%u: gpu-subinstance reset failed. (err = %d)\n",
				gsi_ptr->gsi_idx, ret);
	}

exit:
	gsi_ptr->gsi_state = GSI_STATE_STOPPED;
}

static void *panthor_arbiter_sched_create(struct device *dev, void *gsi_ptr, u32 gsi_idx,
					  struct panthor_arb_gsi_cb gsi_cb,
					  struct panthor_arb *arb_hndl,
					  struct panthor_arb_gsi_sched_cb gsi_sched_cb,
					  struct panthor_arb_gsi_sched_ops *sched_ops)
{
	void *sched_ptr;

	/* Selecting the round robin scheduler by default for now */
	sched_ptr = sched_func_arr[PANTHOR_ARBITER_SCHED_ROUND_ROBIN].create(
		dev, gsi_ptr, gsi_idx, gsi_cb, arb_hndl, gsi_sched_cb, sched_ops);

	if (!sched_ptr)
		return NULL;
	return sched_ptr;
}

static void panthor_arbiter_sched_destroy(void *sched_ptr)
{
	/* Selecting the round robin scheduler by default for now */
	sched_func_arr[PANTHOR_ARBITER_SCHED_ROUND_ROBIN].destroy(sched_ptr);
}

struct panthor_arb_gpu_subinstance *panthor_arbiter_gsi_create(struct device *dev, u32 gsi_idx,
							 struct panthor_arb_gsi_cb gsi_cb,
							 struct panthor_arb *arb_hndl)
{
	struct panthor_arb_gpu_subinstance *gsi_ptr;
	struct panthor_arb_gsi_sched_cb gsi_sched_cb = { .get_assigned_vm = handle_get_assigned_vm,
						      .grant_gpu = handle_grant_gpu,
						      .gpu_lost = handle_gpu_lost,
						      .gpu_stop = handle_gpu_stop,
						      .unassign_vm = handle_unassign_vm,
						      .get_active_vm = handle_get_active_vm };

	if (!dev || !arb_hndl) {
		dev_err(dev, "GSI#%u: Null parameter. (dev = %pK, arb_hndl = %pK)\n", gsi_idx, dev,
			arb_hndl);
		return NULL;
	}

	/* Function param check */
	if (!gsi_cb.cb_lock || !gsi_cb.cb_lock_assert_held || !gsi_cb.cb_unlock ||
	    !gsi_cb.cb_active || !gsi_cb.cb_idle) {
		dev_err(dev, "GSI#%u: Empty callback.\n", gsi_idx);
		return NULL;
	}

	/* Allocate memory */
	gsi_ptr = kzalloc(sizeof(struct panthor_arb_gpu_subinstance), GFP_KERNEL);
	if (!gsi_ptr)
		return NULL;

	/* Initialize fields */
	gsi_ptr->dev = dev;
	gsi_ptr->arb_hndl = arb_hndl;
	gsi_ptr->gsi_idx = gsi_idx;
	gsi_ptr->gsi_cb = gsi_cb;
	gsi_ptr->yield_idle_sent = false;
	gsi_ptr->single_vm_no_stop = false;
	gsi_ptr->force_stop = false;
	gsi_ptr->vm_request_count = 0;
	gsi_ptr->active_vm = NULL;
	gsi_ptr->gsi_state = GSI_STATE_STARTED;

	gsi_ptr->last_utilization_report = ktime_get();
	gsi_ptr->last_grant_timestamp = gsi_ptr->last_utilization_report;
	gsi_ptr->last_stop_timestamp = gsi_ptr->last_utilization_report;
	gsi_ptr->gpu_active_sum = 0;
	gsi_ptr->gpu_stopping_sum = 0;

	gsi_ptr->epoch = 0;
	gsi_ptr->yield_timeout_epoch = 0;

	init_waitqueue_head(&gsi_ptr->vm_stop_wait);
	gsi_ptr->vm_stopped = false;

	gsi_ptr->sched_ptr = panthor_arbiter_sched_create(dev, gsi_ptr, gsi_idx, gsi_cb, arb_hndl,
						       gsi_sched_cb, &gsi_ptr->sched_ops);

	if (gsi_ptr->sched_ptr == NULL) {
		dev_err(dev, "GSI#%u: Failed to create scheduler.\n", gsi_idx);
		panthor_arbiter_gsi_destroy(gsi_ptr);
		return NULL;
	}

	hrtimer_setup(&gsi_ptr->gsi_yield_timer, gsi_timer_cb, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	gsi_ptr->gsi_yield_timer_wq =
		alloc_workqueue("panthor_arb_gsi_D%uP%u", WQ_UNBOUND, 0, dev->id, gsi_idx);
	INIT_DELAYED_WORK(&gsi_ptr->gsi_yield_timeout_work, timeout_work);

	return gsi_ptr;
}

void panthor_arbiter_gsi_destroy(struct panthor_arb_gpu_subinstance *gsi_ptr)
{
	if (!gsi_ptr)
		return;

	hrtimer_cancel(&gsi_ptr->gsi_yield_timer);
	cancel_delayed_work_sync(&gsi_ptr->gsi_yield_timeout_work);

	if (gsi_ptr->gsi_yield_timer_wq)
		destroy_workqueue(gsi_ptr->gsi_yield_timer_wq);

	if (gsi_ptr->sched_ptr)
		panthor_arbiter_sched_destroy(gsi_ptr->sched_ptr);

	kfree(gsi_ptr);
}
