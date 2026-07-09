// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <kunit/static_stub.h>
#include <linux/cleanup.h>
#include <linux/interrupt.h>
#include <linux/kfifo.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>

#include "panthor_aw.h"
#include "panthor_device.h"
#include "panthor_fw.h"
#include "panthor_hw.h"
#include "panthor_regs.h"
#include "panthor_trace.h"

#include "include/am/panthor_arb_vm_protocol.h"

#define VM_ARB_INIT_NO_ACK 0x0
#define VM_ARB_INIT_ACK 0x1
#define VM_ARB_INIT_NO_REQ 0x0

#define AW_INTERRUPTS_MASK                                      \
	(WINDOW_IRQ_MESSAGE | WINDOW_IRQ_INVALID_ACCESS |       \
	 WINDOW_IRQ_WINDOW_OPENING | WINDOW_IRQ_WINDOW_OPENED | \
	 WINDOW_IRQ_WINDOW_CLOSED)

#ifdef CONFIG_DRM_PANTHOR_HANDSHAKE_TIMEOUT_MS
#define HANDSHAKE_TIMEOUT_MS CONFIG_DRM_PANTHOR_HANDSHAKE_TIMEOUT_MS
#else
#define HANDSHAKE_TIMEOUT_MS 1000
#endif

#define QUICK_POLL_TIMEOUT_MS 500
#define QUICK_POLL_TIMEOUT_US (QUICK_POLL_TIMEOUT_MS * 1000)
#define POLL_DELAY_US 10

/**
 * struct panthor_aw - Access Window internal data.
 *
 * Used to manage internal states and messages to and from the Resource Group.
 */
struct panthor_aw {
	/** @ptdev: Pointer Panthor device structure */
	struct panthor_device *ptdev;

	/** @irq: GPU irq. */
	struct panthor_irq irq;

	/** @aw_state: State of the access window */
	atomic_t aw_state;

	/** @waitqueue: AW event wait queue */
	wait_queue_head_t waitqueue;

	/** @wq: AW workqueue */
	struct workqueue_struct *wq;

	/** @msg_work: Messaging retry work */
	struct work_struct msg_work;

	/** @suspend_work: Suspend message work */
	struct work_struct suspend_work;

	/** @msg_lock: Spinlock guarding message access. This might be called in irq context. */
	spinlock_t msg_lock;

	/** @msg_fifo: Message send FIFO queue */
	DECLARE_KFIFO(msg_fifo, u64, 4);

	/** @protocol_version: Arbiter-VM protocol version */
	u8 protocol_version;

	/** @assigned: Indicate if AW is assigned */
	bool assigned;
	/** @max_shader_count: Maximum possible shader count for the partition */
	u8 max_shader_count;

	/** @max_nx_count: Maximum possible NX count for the partition */
	u8 max_nx_count;
};

static void panthor_aw_set_state(struct panthor_device *ptdev, enum aw_states state)
{
	int old_state = atomic_xchg(&ptdev->aw->aw_state, state);

	trace_panthor_aw_set_state(ptdev, old_state, state);
}

static bool panthor_aw_try_set_state(struct panthor_device *ptdev,
				     enum aw_states expected_state, enum aw_states new_state)
{
	int old_state = atomic_cmpxchg(&ptdev->aw->aw_state, expected_state, new_state);
	bool res = (old_state == expected_state);

	if (res)
		trace_panthor_aw_set_state(ptdev, old_state, new_state);

	return res;
}

static int panthor_aw_wait_state(struct panthor_device *ptdev, enum aw_states state,
				    u32 timeout_ms)
{
	struct panthor_aw *aw = ptdev->aw;
	u32 remaining_ms = timeout_ms - QUICK_POLL_TIMEOUT_MS;
	int st;

	if (!read_poll_timeout_atomic(atomic_read, st, st == state,
				      POLL_DELAY_US, QUICK_POLL_TIMEOUT_US,
				      false, &aw->aw_state))
		return 0;

	if (!wait_event_timeout(aw->waitqueue,
				atomic_read(&aw->aw_state) == state,
				msecs_to_jiffies(remaining_ms))) {
		if (atomic_read(&aw->aw_state) != state)
			return -ETIMEDOUT;
	}

	return 0;
}

static void panthor_aw_suspend_work(struct work_struct *work)
{
	struct panthor_aw *aw = container_of(work, struct panthor_aw, suspend_work);
	struct panthor_device *ptdev = aw->ptdev;

	pm_runtime_force_suspend(ptdev->base.dev);
	if (ptdev->base.dev->power.needs_force_resume) {
		if (ptdev->pm.is_system_suspending)
			drm_info(&ptdev->base, "Forced resume skipped on system suspend");
		else if (drm_dev_is_unplugged(&ptdev->base))
			drm_info(&ptdev->base, "Forced resume skipped due to unplug");
		else {
			pm_runtime_force_resume(ptdev->base.dev);
			drm_info(&ptdev->base, "Forced resume done");
		}
	} else
		pm_runtime_enable(ptdev->base.dev);
}

static void panthor_aw_queue_suspend_work(struct panthor_device *ptdev)
{
	queue_work(ptdev->aw->wq, &ptdev->aw->suspend_work);
}

static char *get_message_string(u64 message)
{
	u8 msg_id;

	if (unlikely(get_msg_id(&message, &msg_id)))
		return "FAILED_TO_GET_MSG_ID";

	switch (msg_id) {
	case ARB_VM_GPU_STOP:
		return "ARB_VM_GPU_STOP";
	case ARB_VM_INIT:
		return "ARB_VM_INIT";
	case VM_ARB_INIT:
		return "VM_ARB_INIT";
	case VM_ARB_GPU_REQUEST:
		return "VM_ARB_GPU_REQUEST";
	case VM_ARB_GPU_STOPPED:
		return "VM_ARB_GPU_STOPPED";
	}

	return "UNSUPPORTED_MESSAGE_ID";
}

static void panthor_aw_write_message(struct panthor_device *ptdev, u64 message)
{
	gpu_write64(ptdev, AM_OUTGOING_MESSAGE0, message);
	trace_panthor_aw_msg_send(ptdev, message, get_message_string(message));
}

static void panthor_aw_msg_retry_work(struct work_struct *work)
{
	struct panthor_aw *aw = container_of(work, struct panthor_aw, msg_work);
	struct panthor_device *ptdev = aw->ptdev;
	u64 message;

	guard(spinlock_irqsave)(&aw->msg_lock);

	if (gpu_read(ptdev, AM_OUTGOING_MESSAGE_STATUS)) {
		queue_work(aw->wq, &aw->msg_work);
		return;
	}

	if (!kfifo_get(&aw->msg_fifo, &message)) {
		drm_warn(&ptdev->base, "MSG fifo: Empty on msg retry work.");
		return;
	}

	panthor_aw_write_message(ptdev, message);

	if (!kfifo_is_empty(&aw->msg_fifo))
		queue_work(aw->wq, &aw->msg_work);
}

static void panthor_aw_queue_message(struct panthor_device *ptdev,  u64 message)
{
	struct panthor_aw *aw = ptdev->aw;

	if (!kfifo_put(&aw->msg_fifo, message))
		drm_err(&ptdev->base, "MSG fifo: Full! Failed to queue 0x%llx", message);

	queue_work(aw->wq, &aw->msg_work);
}

static void panthor_aw_send_message(struct panthor_device *ptdev, u64 message)
{
	struct panthor_aw *aw = ptdev->aw;

	guard(spinlock_irqsave)(&aw->msg_lock);

	if (!kfifo_is_empty(&aw->msg_fifo) || gpu_read(ptdev, AM_OUTGOING_MESSAGE_STATUS)) {
		drm_dbg(&ptdev->base, "MSG stat: Pending. queueing %s (0x%llx)",
			get_message_string(message), message);
		panthor_aw_queue_message(ptdev, message);
		return;
	}

	panthor_aw_write_message(ptdev, message);
}

static void panthor_aw_send_handshake(struct panthor_device *ptdev, u8 ack, u8 version)
{
	u64 message;

	vm_arb_init_build_msg(ack, version, VM_ARB_INIT_NO_REQ, &message);
	panthor_aw_send_message(ptdev, message);
}

static void panthor_aw_handle_handshake(struct panthor_device *ptdev, u64 message)
{
	struct panthor_aw *aw = ptdev->aw;
	u8 recv_ack, recv_version;
	u8 max_shader_count;
	u8 max_nx_count;

	if (get_msg_init_ack(&message, &recv_ack))
		return;

	if (get_msg_protocol_version(&message, &recv_version))
		return;

	if (recv_version > CURRENT_VERSION || recv_version < MIN_SUPPORTED_VERSION) {
		drm_err(&ptdev->base, "unsupported protocol version 0x%x. MIN: 0x%x CUR: 0x%x",
			recv_version, MIN_SUPPORTED_VERSION, CURRENT_VERSION);
	}

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_MULTIPARTITION) &&
	    recv_version >= ARB_VM_PROTOCOL_V3 &&
	    !get_msg_max_counts(&message, &max_shader_count, &max_nx_count)) {
		aw->max_shader_count = max_shader_count;
		aw->max_nx_count = max_nx_count;

		ptdev->gpu_info.max_shader_count = max_shader_count;
		ptdev->gpu_info.max_nx_count = max_nx_count;
	}

	if (!recv_ack) {
		if (aw->assigned) {
			aw->assigned = false;
			panthor_aw_queue_suspend_work(ptdev);
		}
		/* respond to init */
		panthor_aw_send_handshake(ptdev, VM_ARB_INIT_ACK,
					  min(recv_version, CURRENT_VERSION));

		if (atomic_read(&aw->aw_state) == PANTHOR_AW_STATE_GPU_REQUEST) {
			u64 msg;

			vm_arb_gpu_request_build_msg(0, &msg);
			panthor_aw_set_state(ptdev, PANTHOR_AW_STATE_GPU_REQUEST);
			panthor_aw_send_message(ptdev, msg);
		}
	}

	aw->protocol_version = recv_version;

	if (atomic_read(&aw->aw_state) == PANTHOR_AW_STATE_INIT) {
		panthor_aw_set_state(ptdev, PANTHOR_AW_STATE_READY);
		wake_up_all(&aw->waitqueue);
	}
}

static void panthor_aw_handle_message(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;
	u64 message = gpu_read64(ptdev, AM_INCOMING_MESSAGE0);
	u8 msg_id = 0;

	if (unlikely(get_msg_id(&message, &msg_id))) {
		drm_warn(&ptdev->base, "failed to get msg id");
		return;
	}

	trace_panthor_aw_msg_recv(ptdev, message, get_message_string(message));

	switch (msg_id) {
	case ARB_VM_INIT:
		panthor_aw_handle_handshake(ptdev, message);
		break;
	case ARB_VM_GPU_STOP:
		if (atomic_read(&aw->aw_state) == PANTHOR_AW_STATE_GPU_GRANTED) {
			panthor_aw_set_state(ptdev, PANTHOR_AW_STATE_GPU_STOP);
			panthor_aw_queue_suspend_work(ptdev);
		}
		break;
	default:
		drm_err(&ptdev->base, "Unknown msg id 0x%x", msg_id);
		return;
	}
}

static void panthor_aw_irq_handler(struct panthor_device *ptdev, u32 status)
{
	struct panthor_aw *aw = ptdev->aw;
	int aw_state = atomic_read(&aw->aw_state);

	if (status & WINDOW_IRQ_MESSAGE)
		panthor_aw_handle_message(ptdev);

	if (status & WINDOW_IRQ_WINDOW_CLOSED) {
		if (!panthor_device_reset_is_pending(ptdev)) {
			if (panthor_yield_enabled(ptdev)) {
				if (aw_state == PANTHOR_AW_STATE_GPU_GRANTED)
					panthor_aw_queue_suspend_work(ptdev);
			} else {
				/* suspend event still in progress. GPU lost. */
				if (aw_state == PANTHOR_AW_STATE_GPU_STOP ||
				    aw_state == PANTHOR_AW_STATE_GPU_GRANTED) {
					drm_err(&ptdev->base, "GPU_LOST");

					panthor_aw_queue_suspend_work(ptdev);
				}
			}
		}
		panthor_aw_set_state(ptdev, PANTHOR_AW_STATE_READY);
		wake_up_all(&aw->waitqueue);
	}

	if (status & WINDOW_IRQ_WINDOW_OPENED) {
		trace_panthor_aw_window_opened(ptdev);

		if (aw_state == PANTHOR_AW_STATE_GPU_REQUEST)
			aw->assigned = true;

		panthor_aw_set_state(ptdev, PANTHOR_AW_STATE_GPU_GRANTED);
		wake_up_all(&aw->waitqueue);
	}

	if (unlikely(status & WINDOW_IRQ_INVALID_ACCESS))
		dev_dbg(ptdev->base.dev, "AW_IRQ: INVALID_ACCESS");

	gpu_write(ptdev, WINDOW_INT_BASE + WINDOW_INT_CLEAR, status);
}

static irqreturn_t panthor_aw_irq_raw_handler(int irq, void *data)
{
	struct panthor_irq *pirq = data;
	struct panthor_device *ptdev = pirq->ptdev;
	u32 window_irq_status;
	enum panthor_irq_state old_state;

	window_irq_status = gpu_read(ptdev, WINDOW_INT_BASE + WINDOW_INT_STAT);
	if (!window_irq_status)
		return IRQ_NONE;

	scoped_guard(spinlock_irqsave, &pirq->mask_lock) {
		old_state = atomic_cmpxchg(&pirq->state,
					PANTHOR_IRQ_STATE_ACTIVE,
					PANTHOR_IRQ_STATE_PROCESSING);
		if (old_state != PANTHOR_IRQ_STATE_ACTIVE)
			return IRQ_NONE;
		gpu_write(ptdev, WINDOW_INT_BASE + WINDOW_INT_MASK, 0);
	}

	panthor_aw_irq_handler(ptdev, window_irq_status);

	scoped_guard(spinlock_irqsave, &pirq->mask_lock) {
		old_state = atomic_cmpxchg(&pirq->state,
					PANTHOR_IRQ_STATE_PROCESSING,
					PANTHOR_IRQ_STATE_ACTIVE);
		if (old_state == PANTHOR_IRQ_STATE_PROCESSING)
			gpu_write(ptdev, WINDOW_INT_BASE + WINDOW_INT_MASK, pirq->mask);
	}
	return IRQ_HANDLED;
}

static void panthor_aw_irq_suspend(struct panthor_irq *pirq)
{
	struct panthor_device *ptdev = pirq->ptdev;
	struct panthor_aw *aw = ptdev->aw;

	scoped_guard(spinlock_irqsave, &pirq->mask_lock) {
		atomic_set(&pirq->state, PANTHOR_IRQ_STATE_SUSPENDING);
		gpu_write(ptdev, WINDOW_INT_BASE + WINDOW_INT_MASK, 0);
	}
	synchronize_irq(pirq->irq);
	cancel_work_sync(&aw->msg_work);
	atomic_set(&pirq->state, PANTHOR_IRQ_STATE_SUSPENDED);
}

static void panthor_aw_irq_resume(struct panthor_irq *pirq)
{
	struct panthor_device *ptdev = pirq->ptdev;

	guard(spinlock_irqsave)(&pirq->mask_lock);

	atomic_set(&pirq->state, PANTHOR_IRQ_STATE_ACTIVE);
	gpu_write(ptdev, WINDOW_INT_BASE + WINDOW_INT_MASK, pirq->mask);
}

static int panthor_aw_irq_request(struct panthor_device *ptdev, int irq, u32 mask)
{
	struct panthor_aw *aw = ptdev->aw;
	struct panthor_irq *pirq = &aw->irq;
	int ret = 0;

	pirq->ptdev = ptdev;
	pirq->irq = irq;
	pirq->mask = mask;
	spin_lock_init(&pirq->mask_lock);

	ret = devm_request_irq(ptdev->base.dev, irq, panthor_aw_irq_raw_handler,
		IRQF_SHARED, "panthor-aw-irq", pirq);
	if (!ret)
		panthor_aw_irq_resume(pirq);

	return ret;
}

static int panthor_aw_request_gpu(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;
	u64 message;
	int ret;

	if (atomic_read(&aw->aw_state) == PANTHOR_AW_STATE_GPU_GRANTED)
		return 0;

	if (atomic_read(&aw->aw_state) == PANTHOR_AW_STATE_GPU_REQUEST)
		goto wait_gpu_granted;

	if (atomic_read(&aw->aw_state) == PANTHOR_AW_STATE_INIT)
		panthor_aw_send_handshake(ptdev, VM_ARB_INIT_NO_ACK, CURRENT_VERSION);

	ret = panthor_aw_wait_state(ptdev, PANTHOR_AW_STATE_READY, HANDSHAKE_TIMEOUT_MS);
	if (ret)
		return ret;

	vm_arb_gpu_request_build_msg(0, &message);
	panthor_aw_set_state(ptdev, PANTHOR_AW_STATE_GPU_REQUEST);
	panthor_aw_send_message(ptdev, message);

wait_gpu_granted:
	ret = panthor_aw_wait_state(ptdev, PANTHOR_AW_STATE_GPU_GRANTED, GPU_REQUEST_TIMEOUT_MS);
	if (ret) {
		drm_err(&ptdev->base, "Timedout waiting %u ms for GPU to be granted",
			 GPU_REQUEST_TIMEOUT_MS);
		panthor_aw_set_state(ptdev, PANTHOR_AW_STATE_READY);
	}

	return ret;
}

int panthor_aw_init(struct panthor_device *ptdev)
{
	struct panthor_aw *aw;
	int irq;
	int ret = 0;

	/* Skip initialization for non-virtualized GPUs */
	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_YIELD))
		return 0;

	aw = drmm_kzalloc(&ptdev->base, sizeof(*aw), GFP_KERNEL);
	if (!aw)
		return -ENOMEM;

	aw->ptdev = ptdev;

	init_waitqueue_head(&aw->waitqueue);
	atomic_set(&aw->aw_state, PANTHOR_AW_STATE_INIT);

	spin_lock_init(&aw->msg_lock);
	INIT_KFIFO(aw->msg_fifo);
	INIT_WORK(&aw->msg_work, panthor_aw_msg_retry_work);
	INIT_WORK(&aw->suspend_work, panthor_aw_suspend_work);

	aw->wq = alloc_ordered_workqueue("panthor-aw-wq", 0);
	if (!aw->wq)
		return -ENOMEM;

	ptdev->aw = aw;

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
	return 0;
#endif

	irq = platform_get_irq_byname(to_platform_device(ptdev->base.dev),
				      "IRQAW");
	if (irq < 0) {
		ret = irq;
		goto out_destroy_wq;
	}

	ret = panthor_aw_irq_request(ptdev, irq, AW_INTERRUPTS_MASK);
	if (ret)
		goto out_destroy_wq;

	ret = panthor_aw_request_gpu(ptdev);
	if (ret)
		goto out_destroy_wq;

	return 0;

out_destroy_wq:
	destroy_workqueue(aw->wq);

	return ret;
}

void panthor_aw_unplug(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;
	u64 message;

	if (!aw)
		return;

	if (atomic_read(&aw->aw_state) != PANTHOR_AW_STATE_GPU_STOPPED) {
		panthor_aw_set_state(ptdev, PANTHOR_AW_STATE_GPU_STOPPED);
		vm_arb_gpu_stopped_build_msg(0, &message);
		panthor_aw_send_message(ptdev, message);
	}

	panthor_aw_irq_suspend(&aw->irq);
	destroy_workqueue(ptdev->aw->wq);
}

int panthor_aw_resume(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;
	int ret;

	if (!aw)
		return 0;

	panthor_aw_irq_resume(&aw->irq);

	ret = panthor_aw_request_gpu(ptdev);
	if (ret) {
		/*
		 * PM Core can be unstable with anything that isn't -EBUSY or
		 * -EAGAIN. Force errors to -EBUSY.
		 */
		return -EBUSY;
	}
	return 0;
}

int panthor_aw_suspend(struct panthor_device *ptdev)
{
	struct panthor_aw *aw = ptdev->aw;
	u64 message;

	if (!aw)
		return 0;

	if (panthor_aw_try_set_state(ptdev, PANTHOR_AW_STATE_GPU_GRANTED,
		PANTHOR_AW_STATE_GPU_STOPPED) ||
	    panthor_aw_try_set_state(ptdev, PANTHOR_AW_STATE_GPU_STOP,
		PANTHOR_AW_STATE_GPU_STOPPED)) {
		/*
		 * TODO: Add check for yield enabled and skip once it is possible to
		 * request yield via GLB_REQ.STATE as the panthor_sched would have
		 * made the yield request.
		 */

		vm_arb_gpu_stopped_build_msg(0, &message);
		panthor_aw_send_message(ptdev, message);

		panthor_aw_wait_state(ptdev, PANTHOR_AW_STATE_READY, HANDSHAKE_TIMEOUT_MS);
	}

	panthor_aw_irq_suspend(&aw->irq);

	return 0;
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/panthor_aw.c"
#endif
