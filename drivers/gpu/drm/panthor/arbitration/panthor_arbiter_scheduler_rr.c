// SPDX-License-Identifier: GPL-2.0 or MIT

/* Copyright 2025 ARM Limited. All rights reserved. */

/*
 * Part of the Mali reference arbiter
 */

#include <linux/hrtimer.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "panthor_arbiter_scheduler.h"
#include "panthor_arbiter_internal.h"

#ifdef CONFIG_DRM_PANTHOR_ARBITRATION_REQUEST_TIMEOUT_MS
#define REQUEST_TIMEOUT_MS CONFIG_DRM_PANTHOR_ARBITRATION_REQUEST_TIMEOUT_MS
#else
#define REQUEST_TIMEOUT_MS			1000
#endif

/* Module parameters */
static int request_timeout = REQUEST_TIMEOUT_MS;
module_param(request_timeout, int, 0644);
MODULE_PARM_DESC(request_timeout, "GPU time in ms before switching to another VM");

/**
 * enum panthor_arb_gsi_sched_state - gpu-subinstance scheduler states
 * @GSI_SCHED_STATE_NO_REQ: No VMs are requesting in current gpu-subinstance.
 * @GSI_SCHED_STATE_SINGLE_REQ: A single VM has requested GPU.
 * @GSI_SCHED_STATE_RUNNING: Multiple VMs are requesting GPU and arbitration
 *                     is required between them.
 * @GSI_SCHED_STATE_GPU_STOPPING: VM has been told to stop using GPU and
 *                          arbiter is waiting for a stopped event.
 *
 * Definition of the possible arbiter scheduler's states
 */
enum panthor_arb_gsi_sched_state {
	GSI_SCHED_STATE_NO_REQ,
	GSI_SCHED_STATE_SINGLE_REQ,
	GSI_SCHED_STATE_RUNNING,
	GSI_SCHED_STATE_GPU_STOPPING,
};

/**
 * struct panthor_arb_gpu_scheduler_rr - Represents the round robin scheduler object which schedules
 *                                 the VMs on the gpu subinstance
 * @dev: Device for arbiter (only single Arbiter device supported).
 * @gsi_ptr: Pointer to gpu-subinstance private data.
 * @gsi_idx: gpu-subinstance index within its Resource Group
 * @req_list: GPU request list
 * @sched_tmr: Timer used during RUNNING and STOPPING states for
 *           scheduler purposes
 * @sched_tmr_wq: Workqueue for safely handling timer events
 * @sched_timeout_work: Timeout work item
 * @sched_tmr_running: TRUE if timer is active, FALSE otherwise
 * @sched_tmr_expired: TRUE if timer has fired and needs to be handled
 * @sched_tmr_lock: Spinlock used to protect the #gsi_tmr_expired variable
 * @gsi_cb: Callback functions for gpu-subinstance
 * @arb_hndl: Arbiter private data handler for callback functions
 * @sched_state: gpu-subinstance scheduler state
 * @gsi_sched_cb: gsi callback functions invoked from scheduler
 */
struct panthor_arb_gpu_scheduler_rr {
	struct device *dev;
	void *gsi_ptr;
	u32 gsi_idx;
	struct list_head req_list;
	/* Scheduling: Timer */
	struct hrtimer sched_tmr;
	struct workqueue_struct *sched_tmr_wq;
	struct work_struct sched_timeout_work;
	bool sched_tmr_running;
	bool sched_tmr_expired;
	spinlock_t sched_tmr_lock;
	struct panthor_arb_gsi_cb gsi_cb;
	struct panthor_arb *arb_hndl;
	enum panthor_arb_gsi_sched_state sched_state;
	/**
	 * @aggr_lost_work: Work item for the aggressive GPU Lost timer
	 */
	struct delayed_work aggr_lost_work;
	struct panthor_arb_gsi_sched_cb gsi_sched_cb;
};

/* Forward declaration */
static void gpu_lost_complete_locked(struct panthor_arb_priv_data *vm,
				     struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr);
static void run_next_vm(struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr);
static void set_gsi_sched_state_locked(struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr,
				       enum panthor_arb_gsi_sched_state new_state);
static const char *gsi_sched_state_text(enum panthor_arb_gsi_sched_state state);
static void timeout_worker(struct work_struct *data);
static void stop_timer_locked(struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr);
static void start_timer_locked(struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr,
			       unsigned long timeout);
static enum hrtimer_restart timer_isr(struct hrtimer *timer);
static bool panthor_arbiter_sched_remove_vm_rr(void *sched_ptr_rr,
					       struct panthor_arb_priv_data *rem_vm, bool req_again,
					       bool gsi_stopping);

/**
 * timer_isr() - Called when timer fires as ISR
 * @timer: timer data
 *
 * Queues a workqueue item to handle the event
 *
 * Return: enum hrtimer_restart, which tells status of the timer.
 */
static enum hrtimer_restart timer_isr(struct hrtimer *timer)
{
	struct panthor_arb_gpu_scheduler_rr *sched_rr;

	sched_rr = container_of(timer, struct panthor_arb_gpu_scheduler_rr, sched_tmr);

	dev_dbg(sched_rr->dev, "P%u: hrtimer_isr\n", sched_rr->gsi_idx);
	spin_lock(&sched_rr->sched_tmr_lock);
	sched_rr->sched_tmr_expired = true;
	queue_work(sched_rr->sched_tmr_wq, &sched_rr->sched_timeout_work);
	spin_unlock(&sched_rr->sched_tmr_lock);
	return HRTIMER_NORESTART;
}

/**
 * start_timer_locked() - Start the timer with a given timeout
 * @sched_ptr_rr: Pointer to round robin scheduler private data.
 * @timeout: Timeout in milliseconds.
 */
static void start_timer_locked(struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr,
			       unsigned long timeout)
{
	unsigned long irqflags;

	if (WARN_ON(!sched_ptr_rr))
		return;

	/* Check if lock is held */
	sched_ptr_rr->gsi_cb.cb_lock_assert_held(sched_ptr_rr->arb_hndl, sched_ptr_rr->gsi_idx);

	spin_lock_irqsave(&sched_ptr_rr->sched_tmr_lock, irqflags);
	sched_ptr_rr->sched_tmr_expired = false;
	spin_unlock_irqrestore(&sched_ptr_rr->sched_tmr_lock, irqflags);
	hrtimer_start(&sched_ptr_rr->sched_tmr, ms_to_ktime(timeout), HRTIMER_MODE_REL);
	sched_ptr_rr->sched_tmr_running = true;
}

/**
 * stop_timer_locked() - Stop the timer
 * @sched_ptr_rr: Pointer to round robin scheduler private data.
 */
static void stop_timer_locked(struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr)
{
	unsigned long irqflags;

	if (WARN_ON(!sched_ptr_rr))
		return;

	/* Check if lock is held */
	sched_ptr_rr->gsi_cb.cb_lock_assert_held(sched_ptr_rr->arb_hndl, sched_ptr_rr->gsi_idx);

	sched_ptr_rr->sched_tmr_running = false;
	hrtimer_cancel(&sched_ptr_rr->sched_tmr);

	spin_lock_irqsave(&sched_ptr_rr->sched_tmr_lock, irqflags);
	sched_ptr_rr->sched_tmr_expired = false;
	spin_unlock_irqrestore(&sched_ptr_rr->sched_tmr_lock, irqflags);
}

/**
 * gpu_lost_complete_locked() - Cleanup after GPU lost completion
 * @arb_vm: Internal Arbiter data for VM
 * @sched_ptr_rr: Pointer to round robin scheduler private data.
 *
 * Clear GPU lost flags and power down GPU if necessary.
 */
static void gpu_lost_complete_locked(struct panthor_arb_priv_data *arb_vm,
				     struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr)
{
	if (WARN_ON(!sched_ptr_rr))
		return;

	/* Check if lock is held */
	sched_ptr_rr->gsi_cb.cb_lock_assert_held(sched_ptr_rr->arb_hndl, sched_ptr_rr->gsi_idx);

	if (!arb_vm)
		return;

	if (arb_vm->gpu_lost) {
		arb_vm->gpu_lost = false;
		dev_dbg(sched_ptr_rr->dev, "VM%u GPU lost complete\n", arb_vm->info.id);
	}
}

/**
 * timeout_worker() - Called when timer expires
 * @data: Used to obtain arbiter data
 *
 * Handles the timeout cases in the RUNNING and GPU_STOPPING states
 */
static void timeout_worker(struct work_struct *data)
{
	struct panthor_arb_gpu_scheduler_rr *sched_rr;
	unsigned long irqflags;

	if (WARN_ON(!data))
		return;

	sched_rr = container_of(data, struct panthor_arb_gpu_scheduler_rr, sched_timeout_work);

	sched_rr->gsi_cb.cb_lock(sched_rr->arb_hndl, sched_rr->gsi_idx);
	if (!sched_rr->sched_tmr_running)
		goto cleanup_mutex;

	spin_lock_irqsave(&sched_rr->sched_tmr_lock, irqflags);
	if (!sched_rr->sched_tmr_expired) {
		/* Timer was stopped/restarted before worker ran */
		spin_unlock_irqrestore(&sched_rr->sched_tmr_lock, irqflags);
		goto cleanup_mutex;
	}
	sched_rr->sched_tmr_expired = false;
	spin_unlock_irqrestore(&sched_rr->sched_tmr_lock, irqflags);

	dev_dbg(sched_rr->dev, "P%u: Timer has expired...\n", sched_rr->gsi_idx);
	sched_rr->sched_tmr_running = false;

	if (!list_empty(&sched_rr->req_list)) {
		dev_dbg(sched_rr->dev, "P%u: GPU time up - suspending.\n", sched_rr->gsi_idx);
		set_gsi_sched_state_locked(sched_rr, GSI_SCHED_STATE_GPU_STOPPING);
		sched_rr->gsi_sched_cb.gpu_stop(sched_rr->gsi_ptr);
	} else
		start_timer_locked(sched_rr, request_timeout);

cleanup_mutex:
	sched_rr->gsi_cb.cb_unlock(sched_rr->arb_hndl, sched_rr->gsi_idx);
}

/**
 * gsi_sched_state_text() - Helper to convert state to string (for debug)
 * @state: State to convert.
 *
 * Return: A null terminated string
 */
static const char *gsi_sched_state_text(enum panthor_arb_gsi_sched_state state)
{
	switch (state) {
	case GSI_SCHED_STATE_NO_REQ:
		return "GSI_SCHED_STATE_NO_REQ";
	case GSI_SCHED_STATE_SINGLE_REQ:
		return "GSI_SCHED_STATE_SINGLE_REQ";
	case GSI_SCHED_STATE_RUNNING:
		return "GSI_SCHED_STATE_RUNNING";
	case GSI_SCHED_STATE_GPU_STOPPING:
		return "GSI_SCHED_STATE_GPU_STOPPING";
	default:
		return "UNKNOWN";
	}
}

/**
 * set_gsi_sched_state_locked() - Used to modify the gpu-subinstance state
 * @sched_ptr_rr: Pointer to round robin scheduler private data.
 * @new_state: New gpu-subinstance state.
 *
 * Mutex must be held when calling this function.
 */
static void set_gsi_sched_state_locked(struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr,
				       enum panthor_arb_gsi_sched_state new_state)
{
	if (WARN_ON(!sched_ptr_rr))
		return;

	/* Check if lock is held */
	sched_ptr_rr->gsi_cb.cb_lock_assert_held(sched_ptr_rr->arb_hndl, sched_ptr_rr->gsi_idx);

	if (sched_ptr_rr->sched_state != new_state) {
		dev_dbg(sched_ptr_rr->dev, "%s -> %s\n",
			gsi_sched_state_text(sched_ptr_rr->sched_state),
			gsi_sched_state_text(new_state));
		sched_ptr_rr->sched_state = new_state;
	}
}

/**
 * run_next_vm() - Run the next VM
 * @sched_ptr_rr: Pointer to round robin scheduler private data.
 *
 * Makes the necessary state transitions based on the current state and VM list.
 * The mutex lock must already be held when calling this function.
 */
static void run_next_vm(struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr)
{
	struct panthor_arb_priv_data *next_vm, *active_vm;
	int ret;

	if (WARN_ON(!sched_ptr_rr))
		return;

	/* Check if lock is held */
	sched_ptr_rr->gsi_cb.cb_lock_assert_held(sched_ptr_rr->arb_hndl, sched_ptr_rr->gsi_idx);

	active_vm = sched_ptr_rr->gsi_sched_cb.get_active_vm(sched_ptr_rr->gsi_ptr);

	if (sched_ptr_rr->sched_state == GSI_SCHED_STATE_GPU_STOPPING)
		stop_timer_locked(sched_ptr_rr);

	if (list_empty(&sched_ptr_rr->req_list))
		set_gsi_sched_state_locked(sched_ptr_rr, GSI_SCHED_STATE_NO_REQ);
	else if (list_is_singular(&sched_ptr_rr->req_list))
		set_gsi_sched_state_locked(sched_ptr_rr, GSI_SCHED_STATE_SINGLE_REQ);
	else
		set_gsi_sched_state_locked(sched_ptr_rr, GSI_SCHED_STATE_RUNNING);

	if (!active_vm) {
		if (!list_empty(&sched_ptr_rr->req_list))
			next_vm = list_first_entry(&sched_ptr_rr->req_list,
						   struct panthor_arb_priv_data, entry);
		else
			return;

		ret = sched_ptr_rr->gsi_sched_cb.grant_gpu(sched_ptr_rr->gsi_ptr, next_vm);

		if (ret)
			return;

		list_del_init(&next_vm->entry);

		start_timer_locked(sched_ptr_rr, request_timeout);
	}
}

static void panthor_arbiter_sched_stop_rr(void *sched_ptr)
{
	struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr =
		(struct panthor_arb_gpu_scheduler_rr *)sched_ptr;

	if (WARN_ON(!sched_ptr_rr))
		return;

	/* Check if lock is held */
	sched_ptr_rr->gsi_cb.cb_lock_assert_held(sched_ptr_rr->arb_hndl, sched_ptr_rr->gsi_idx);

	if (sched_ptr_rr->sched_state != GSI_SCHED_STATE_GPU_STOPPING) {
		/* Issue a stop command */
		if (sched_ptr_rr->sched_tmr_running)
			stop_timer_locked(sched_ptr_rr);

		set_gsi_sched_state_locked(sched_ptr_rr, GSI_SCHED_STATE_GPU_STOPPING);
		sched_ptr_rr->gsi_sched_cb.gpu_stop(sched_ptr_rr->gsi_ptr);
	}
}

static void panthor_arbiter_sched_start_rr(void *sched_ptr)
{
	struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr =
		(struct panthor_arb_gpu_scheduler_rr *)sched_ptr;

	run_next_vm(sched_ptr_rr);
}

static bool panthor_arbiter_sched_add_vm_rr(void *sched_ptr, struct panthor_arb_priv_data *add_vm,
					 bool gsi_stopping)
{
	struct panthor_arb_priv_data *cur_vm;
	struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr =
		(struct panthor_arb_gpu_scheduler_rr *)sched_ptr;

	if (WARN_ON(!sched_ptr_rr || !add_vm))
		return false;

	/* While reassigning, just add the VM to req_list and return */
	if (gsi_stopping) {
		dev_info(sched_ptr_rr->dev, "Reassigning VM-%d to GSI-%d", add_vm->info.id,
			 sched_ptr_rr->gsi_idx);

		/* Add VM to req_list. */
		list_add_tail(&add_vm->entry, &sched_ptr_rr->req_list);
		return true;
	}

	/* gpu_lost operation is complete for the VM */
	gpu_lost_complete_locked(add_vm, sched_ptr_rr);

	/*
	 * If GPU_REQUEST arrives after sending GPU_STOP
	 * then it is likely that a GPU_STOPPED message was missed.
	 * Adjust the state to stopped and add this VM to the
	 * stopped-requested list
	 */
	list_for_each_entry(cur_vm, &sched_ptr_rr->req_list, entry) {
		if (cur_vm == add_vm) {
			dev_dbg(sched_ptr_rr->dev,
				"P%u: VM %u requested GPU when already requested\n",
				sched_ptr_rr->gsi_idx, add_vm->info.id);
			panthor_arbiter_sched_remove_vm_rr(sched_ptr_rr, add_vm, true,
							   gsi_stopping);
			return false;
		}
	}

	dev_dbg(sched_ptr_rr->dev, "VM %u added to request list\n", add_vm->info.id);
	/* handle req_list */
	list_add_tail(&add_vm->entry, &sched_ptr_rr->req_list);

	return true;
}

static bool panthor_arbiter_sched_remove_vm_rr(void *sched_ptr,
					       struct panthor_arb_priv_data *rem_vm, bool req_again,
					       bool gsi_stopping)
{
	struct panthor_arb_priv_data *cur_vm, *tmp_vm;
	bool requested = false;
	struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr =
		(struct panthor_arb_gpu_scheduler_rr *)sched_ptr;
	struct panthor_arb_priv_data *active_vm;

	if (WARN_ON(!sched_ptr_rr || !rem_vm))
		return requested;

	active_vm = sched_ptr_rr->gsi_sched_cb.get_active_vm(sched_ptr_rr->gsi_ptr);

	/* Handle if it's an active VM */
	if (active_vm == rem_vm) {
		if (req_again)
			/* ensure GRANTED is sent again */
			list_add_tail(&rem_vm->entry, &sched_ptr_rr->req_list);
		dev_dbg(sched_ptr_rr->dev,
			"gsi-remove-vm: VM-#%d is an active VM, removing it from GSI-#%d",
			rem_vm->info.id, sched_ptr_rr->gsi_idx);

		/* If active_vm is the one, do hard-stop and run next VM. */
		sched_ptr_rr->gsi_cb.cb_lock_assert_held(sched_ptr_rr->arb_hndl,
							 sched_ptr_rr->gsi_idx);
		sched_ptr_rr->gsi_sched_cb.unassign_vm(sched_ptr_rr->gsi_ptr);
		if (!gsi_stopping)
			run_next_vm(sched_ptr_rr);
	} else if (list_empty(&rem_vm->entry) && req_again) {
		/*
		 * The VM was previously forcibly removed because it didn't
		 * release the GPU in time. The VM is no longer in the arbiter
		 * request list so it needs to be added again if the req_again
		 * parameter is true, otherwise the VM will not be able to
		 * access the GPU.
		 */
		dev_dbg(sched_ptr_rr->dev, "P%u - vm->entry is empty. requesting gpu for VM %u\n",
			sched_ptr_rr->gsi_idx, rem_vm->info.id);

		list_add_tail(&rem_vm->entry, &sched_ptr_rr->req_list);

		if (!gsi_stopping)
			run_next_vm(sched_ptr_rr);
	}

	/* Handle GPU lost if it was being done. */
	gpu_lost_complete_locked(rem_vm, sched_ptr_rr);
	if (!req_again) {
		/* Remove from req_list if it is requested. */
		list_for_each_entry_safe(cur_vm, tmp_vm, &sched_ptr_rr->req_list, entry) {
			if (cur_vm->info.id == rem_vm->info.id) {
				dev_dbg(sched_ptr_rr->dev,
					"gsi-remove-vm: Removing VM-#%d from req_list of GSI-#%d",
					rem_vm->info.id, sched_ptr_rr->gsi_idx);
				list_del_init(&cur_vm->entry);
				requested = true;
				break;
			}
		}
	}

	return requested;
}

void *panthor_arbiter_sched_create_rr(struct device *dev, void *gsi_ptr, u32 gsi_idx,
				   struct panthor_arb_gsi_cb gsi_cb, struct panthor_arb *arb_hndl,
				   struct panthor_arb_gsi_sched_cb gsi_sched_cb,
				   struct panthor_arb_gsi_sched_ops *sched_ops)
{
	struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr;

	if (!gsi_ptr)
		return NULL;

	sched_ptr_rr = kzalloc(sizeof(struct panthor_arb_gpu_scheduler_rr), GFP_KERNEL);

	if (!sched_ptr_rr)
		return NULL;

	spin_lock_init(&sched_ptr_rr->sched_tmr_lock);
	hrtimer_setup(&sched_ptr_rr->sched_tmr, timer_isr, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	INIT_LIST_HEAD(&sched_ptr_rr->req_list);
	sched_ptr_rr->sched_tmr_wq =
		alloc_workqueue("panthor_arb_D%uP%u", WQ_UNBOUND, 0, dev->id, gsi_idx);
	INIT_WORK(&sched_ptr_rr->sched_timeout_work, timeout_worker);

	sched_ptr_rr->dev = dev;
	sched_ptr_rr->gsi_ptr = gsi_ptr;
	sched_ptr_rr->gsi_idx = gsi_idx;
	sched_ptr_rr->gsi_cb = gsi_cb;
	sched_ptr_rr->arb_hndl = arb_hndl;
	sched_ptr_rr->gsi_sched_cb = gsi_sched_cb;

	sched_ops->sched_add_vm = panthor_arbiter_sched_add_vm_rr;
	sched_ops->sched_remove_vm = panthor_arbiter_sched_remove_vm_rr;
	sched_ops->sched_start = panthor_arbiter_sched_start_rr;
	sched_ops->sched_stop = panthor_arbiter_sched_stop_rr;

	return sched_ptr_rr;
}

void panthor_arbiter_sched_destroy_rr(void *sched_ptr)
{
	struct panthor_arb_gpu_scheduler_rr *sched_ptr_rr =
		(struct panthor_arb_gpu_scheduler_rr *)sched_ptr;

	if (!sched_ptr_rr)
		return;

	if (sched_ptr_rr->sched_tmr_running)
		hrtimer_cancel(&sched_ptr_rr->sched_tmr);

	if (sched_ptr_rr->sched_tmr_wq)
		destroy_workqueue(sched_ptr_rr->sched_tmr_wq);

	kfree(sched_ptr_rr);
}
