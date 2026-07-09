// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <linux/kfifo.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

#include "am/panthor_arb_vm_protocol.h"

#include "panthor_arbitration.h"
#include "panthor_arbiter.h"
#include "panthor_subsystem.h"
#include "panthor_resource_group.h"

#include "panthor_arbitration_trace.h"

#define AM_SLICE_MASK				0x40
#define   AM_SLICE_MASK_SIZE			8
#define AM_PARTITION_MASK			0x44
#define AM_AW_MASK				0x48

#define AM_IRQ_RAWSTAT				0x80
#define AM_IRQ_CLEAR				0x84
#define AM_IRQ_MASK				0x88
#define AM_IRQ_STATUS				0x8C
#define   IRQ_MESSAGE_MASK			GENMASK(15, 0)
#define   IRQ_MESSAGE(x)			FIELD_GET(IRQ_MESSAGE_MASK, x)
#define   IRQ_INVALID_AW			BIT(16)

#define AM_AW_MESSAGE(n)			(0x100 + ((n) * 0x20))
#define   AM_INCOMING_MESSAGE0			0x0
#define   AM_INCOMING_MESSAGE1			0x4
#define   AM_OUTGOING_MESSAGE_STATUS		0x8
#define   AM_OUTGOING_MESSAGE0			0xC
#define   AM_OUTGOING_MESSAGE1			0x10

#define RESOURCE_GROUP_IRQ_MASK			GENMASK(31, 0)
#define MAX_AW_COUNT				16

#define WAIT_SUSPEND_POLL_DELAY_US 100
#define RESOURCE_GROUP_IDLE_TIMEOUT_US CONFIG_DRM_PANTHOR_AM_RESOURCE_GROUP_IDLE_TIMEOUT_US

#define INIT_MSG_ACK 0x1

static unsigned long long nx_per_slice;
module_param(nx_per_slice, ullong, 0444);
MODULE_PARM_DESC(nx_per_slice,
		 "64-bit value where the number of NXs for slice x is encoded in byte x");

struct rg_aw_msg {
	spinlock_t lock;
	DECLARE_KFIFO(send_fifo, u64, 4);
	DECLARE_KFIFO(recv_fifo, u64, 4);
};

struct rg_aw_data {
	enum rg_aw_state state;
	u8 version_in_use;
	struct rg_aw_msg msg;
	struct mutex mutex;
};

struct panthor_resource_group {
	struct panthor_subsystem *s;
	struct resource_group_ops rg_ops;

	struct rg_aw_data aw_data[MAX_AW_COUNT];

	struct workqueue_struct *wq;
	struct work_struct msg_process_work;
	struct work_struct msg_retry_work;

	struct panthor_arbiter *arb;

	u8 max_shader_count;
	u8 max_nx_count;
};

static u8 panthor_resource_group_get_max_shader_count(struct panthor_subsystem *s);
static u8 panthor_resource_group_get_max_nx_count(struct panthor_subsystem *s);

static int rg_set_aw_state(struct panthor_resource_group *rg, u32 aw_id, enum rg_aw_state state)
{
	struct rg_aw_data *data = &rg->aw_data[aw_id];
	int old_state = data->state;

	lockdep_assert_held(&data->mutex);

	data->state = state;

	trace_panthor_arbitration_aw_state(rg->s->dev, aw_id, old_state, state);

	return 0;
}

static bool rg_outgoing_message_pending(struct panthor_resource_group *rg, u32 aw_id)
{
	const u32 offset = AM_AW_MESSAGE(aw_id) + AM_OUTGOING_MESSAGE_STATUS;

	return gpu_read(rg->s->iomem, offset);
}

static void rg_retry_messages(struct work_struct *work)
{
	struct panthor_resource_group *rg = container_of(
		work, struct panthor_resource_group, msg_retry_work);
	struct panthor_subsystem *s = rg->s;
	bool pending = false;

	if (panthor_subsystem_suspended(s))
		return;

	for (u32 aw_id = 0; aw_id < MAX_AW_COUNT; aw_id++) {
		struct rg_aw_msg *msg = &rg->aw_data[aw_id].msg;
		u64 message;

		scoped_guard(spinlock_irqsave, &msg->lock) {
			if (kfifo_is_empty(&msg->send_fifo))
				continue;

			if (rg_outgoing_message_pending(rg, aw_id)) {
				pending = true;
				continue;
			}

			if (!kfifo_get(&msg->send_fifo, &message)) {
				dev_warn(s->dev,
					 "AW%u msg send fifo: unexpectedly empty",
					 aw_id);
				continue;
			}

			gpu_write64(s->iomem,
				    AM_AW_MESSAGE(aw_id) + AM_OUTGOING_MESSAGE0,
				    message);
			trace_panthor_arbitration_msg_send(s->dev, aw_id, message);

			if (!kfifo_is_empty(&msg->send_fifo))
				pending = true;
		}
	}

	if (pending)
		queue_work(rg->wq, &rg->msg_retry_work);

	panthor_subsystem_runtime_mark_last_busy(s);
}

static void rg_send_message(struct panthor_resource_group *rg, u32 aw_id,
			    u64 message)
{
	struct panthor_subsystem *s = rg->s;
	struct rg_aw_msg *msg = &rg->aw_data[aw_id].msg;
	const u32 outgoing_message_reg = AM_AW_MESSAGE(aw_id) + AM_OUTGOING_MESSAGE0;
	unsigned long flags;

	spin_lock_irqsave(&msg->lock, flags);

	if (!kfifo_is_empty(&msg->send_fifo) || rg_outgoing_message_pending(rg, aw_id)) {
		dev_dbg(s->dev, "AW%u msg status: Pending. queueing msg 0x%llx",
			aw_id, message);

		if (!kfifo_put(&msg->send_fifo, message))
			dev_err(s->dev,
				"AW%u msg send fifo: Full. Failed to queue msg 0x%llx",
				aw_id, message);

		queue_work(rg->wq, &rg->msg_retry_work);

		goto out;
	}

	gpu_write64(s->iomem, outgoing_message_reg, message);
	trace_panthor_arbitration_msg_send(rg->s->dev, aw_id, message);

out:
	spin_unlock_irqrestore(&msg->lock, flags);
}

static void send_init_message(struct panthor_resource_group *rg, u32 aw_id,
			      u8 ack, u8 version)
{
	u64 message;

	/*
	 * max_l2_slices can be obtained for L2_FEATURES in GPU_DISCOVER. We
	 * will skip sending it via this protocol as the RG has no way to easily
	 * compute this value.
	 */
	arb_vm_init_build_msg(ack, version, &message);

	if (panthor_am_has_multi_partition(&rg->s->props) &&
	    version >= ARB_VM_PROTOCOL_V3)
		set_msg_max_counts(rg->max_shader_count, rg->max_nx_count,
				   &message);
	rg_send_message(rg, aw_id, message);
}

static int rg_validate_init(struct panthor_resource_group *rg, u32 aw_id,
			    u8 recv_version)
{
	struct rg_aw_data *aw_data = &rg->aw_data[aw_id];

	lockdep_assert_held(&aw_data->mutex);

	/*
	 * We sent CURRENT_VERSION to the AW. If it responds with a version that
	 * is greater or less than what we can support, fail the handshake.
	 */
	if (recv_version > CURRENT_VERSION || recv_version < MIN_SUPPORTED_VERSION) {
		rg_set_aw_state(rg, aw_id, HANDSHAKE_FAILED);
		dev_err(rg->s->dev, "Protocol handshake failed with AW %u", aw_id);
		return -EPERM;
	}

	aw_data->version_in_use = recv_version;
	rg_set_aw_state(rg, aw_id, HANDSHAKE_DONE);

	return 0;
}

static int rg_respond_to_init(struct panthor_resource_group *rg, u32 aw_id,
			      u8 recv_version)
{
	struct rg_aw_data *aw_data = &rg->aw_data[aw_id];
	u8 sending_version;

	lockdep_assert_held(&aw_data->mutex);

	/* If the received version is not supported the handshake fails */
	if (recv_version < MIN_SUPPORTED_VERSION) {
		rg_set_aw_state(rg, aw_id, HANDSHAKE_FAILED);
		dev_err(rg->s->dev, "Protocol handshake failed with AW%u",
			aw_id);

		/* Send higher version to make sure the other side also fails */
		send_init_message(rg, aw_id, INIT_MSG_ACK,
				  MIN_SUPPORTED_VERSION);
		return -EPERM;
	}

	/* Reply with the lowest of the two to ensure compatibility. */
	sending_version = min(CURRENT_VERSION, recv_version);
	rg_set_aw_state(rg, aw_id, HANDSHAKE_DONE);
	aw_data->version_in_use = sending_version;

	send_init_message(rg, aw_id, INIT_MSG_ACK, sending_version);
	return 0;
}

static void rg_start_init(struct panthor_resource_group *rg, u32 aw_id)
{
	lockdep_assert_held(&rg->aw_data[aw_id].mutex);

	send_init_message(rg, aw_id, 0, CURRENT_VERSION);
	rg_set_aw_state(rg, aw_id, HANDSHAKE_IN_PROGRESS);
}

static int rg_process_protocol_handshake(struct panthor_resource_group *rg,
					 u32 aw_id, u64 message)
{
	struct rg_aw_data *aw_data = &rg->aw_data[aw_id];
	u8 recv_version;
	u8 recv_ack;


	if (get_msg_protocol_version(&message, &recv_version) ||
	    get_msg_init_ack(&message, &recv_ack))
		return -EPERM;

	guard(mutex)(&aw_data->mutex);

	switch (aw_data->state) {
	case HANDSHAKE_DONE:
	case HANDSHAKE_INIT:
		if (recv_ack == 1) {
			dev_dbg(rg->s->dev,
				"Unexpected message from AW%u. Handshake not started by RG",
				aw_id);
			return -EPERM;
		}

		return rg_respond_to_init(rg, aw_id, recv_version);
	case HANDSHAKE_IN_PROGRESS:
		if (recv_ack != 1)
			rg_respond_to_init(rg, aw_id, recv_version);

		return rg_validate_init(rg, aw_id, recv_version);
	case HANDSHAKE_FAILED:
		dev_err(rg->s->dev,
			"Unexpected message from AW%u. Handshake failed",
			aw_id);
		return -EPERM;
	}

	return 0;
}

static void rg_process_msg_from_vm(struct panthor_resource_group *rg, u32 aw_id,
				   u64 message)
{
	struct rg_aw_data *aw_data = &rg->aw_data[aw_id];
	u8 message_id;

	get_msg_id(&message, &message_id);

	scoped_guard(mutex, &aw_data->mutex) {
		enum rg_aw_state state = aw_data->state;

		if (state != HANDSHAKE_DONE && message_id != VM_ARB_INIT) {
			dev_warn(rg->s->dev,
				 "Handshake not completed, msg (0x%llx) from AW%u ignored",
				 message, aw_id);
			return;
		}
	}

	trace_panthor_arbitration_rg_process_msg(rg->s->dev, message_id);

	switch (message_id) {
	case VM_ARB_INIT:
		rg_process_protocol_handshake(rg, aw_id, message);
		break;
	case VM_ARB_GPU_REQUEST:
		panthor_arbitration_gpu_request(aw_id, rg->arb);
		break;
	case VM_ARB_GPU_STOPPED:
		panthor_arbitration_gpu_stopped(aw_id, rg->arb);
		break;
	default:
		dev_warn(rg->s->dev, "Unsupported message ID (%u)", message_id);
		break;
	}
}

static void rg_process_messages(struct work_struct *work)
{
	struct panthor_resource_group *rg = container_of(
		work, struct panthor_resource_group, msg_process_work);
	bool pending = false;
	u32 aw_id;

	if (panthor_subsystem_suspended(rg->s))
		return;

	for (aw_id = 0; aw_id < MAX_AW_COUNT; aw_id++) {
		struct rg_aw_msg *msg = &rg->aw_data[aw_id].msg;
		u64 message = 0;

		scoped_guard(spinlock_irqsave, &msg->lock) {
			if (!kfifo_get(&msg->recv_fifo, &message))
				continue;

			if (!kfifo_is_empty(&msg->recv_fifo))
				pending = true;
		}

		if (message)
			rg_process_msg_from_vm(rg, aw_id, message);
	}

	if (pending)
		queue_work(rg->wq, &rg->msg_process_work);

	panthor_subsystem_runtime_mark_last_busy(rg->s);
}

static void rg_read_incoming_message(struct panthor_resource_group *rg, u32 aw_id)
	__acquires(&rg->aw_data[aw_id].msg.lock)
	__releases(&rg->aw_data[aw_id].msg.lock)
{
	struct panthor_subsystem *s = rg->s;
	struct rg_aw_msg *msg = &rg->aw_data[aw_id].msg;
	const u32 incoming_msg_reg = AM_AW_MESSAGE(aw_id) + AM_INCOMING_MESSAGE0;
	unsigned long flags;
	u64 message;

	spin_lock_irqsave(&msg->lock, flags);

	if (kfifo_is_full(&msg->recv_fifo)) {
		dev_warn(s->dev, "AW%u recv fifo full", aw_id);

		/*
		 * Skip clearing the message IRQ until we can add new messages
		 * into the recv fifo.
		 */
		goto out;
	}

	message = gpu_read64(s->iomem, incoming_msg_reg);

	/* The fifo must have space given we are holding the lock. */
	kfifo_put(&msg->recv_fifo, message);

	gpu_write(s->iomem, AM_IRQ_CLEAR, BIT(aw_id));

	trace_panthor_arbitration_msg_recv(rg->s->dev, aw_id, message);
out:
	spin_unlock_irqrestore(&msg->lock, flags);
}

static int rg_initialize_communication(struct panthor_resource_group *rg)
{
	unsigned long irq_status;
	u8 aw_id;

	irq_status = gpu_read(rg->s->iomem, AM_IRQ_RAWSTAT) & IRQ_MESSAGE_MASK;

	for_each_set_bit(aw_id, &irq_status, MAX_AW_COUNT)
		rg_read_incoming_message(rg, aw_id);

	/* Synchronously process any new incoming messages */
	rg_process_messages(&rg->msg_process_work);
	return 0;
}

static void rg_initialize_handshake(struct panthor_resource_group *rg)
{
	unsigned long aw_mask = panthor_resource_group_get_aw_mask(rg->s);
	u32 aw_id;

	for_each_set_bit(aw_id, &aw_mask, MAX_AW_COUNT) {
		struct rg_aw_data *aw_data = &rg->aw_data[aw_id];

		guard(mutex)(&aw_data->mutex);

		if (aw_data->state == HANDSHAKE_INIT)
			rg_start_init(rg, aw_id);
	}
}

static irqreturn_t resource_group_irq_raw_handler(int irq, void *data)
{
	struct panthor_subsystem *s = data;
	struct panthor_resource_group *rg = s->priv;
	unsigned long irq_status;
	u32 aw_id;
	enum panthor_subsystem_irq_state old_state;

	if (panthor_subsystem_suspended(rg->s))
		return IRQ_NONE;

	irq_status = gpu_read(s->iomem, AM_IRQ_STATUS);
	if (!irq_status)
		return IRQ_NONE;

	scoped_guard(spinlock_irqsave, &s->irq.mask_lock) {
		old_state = atomic_cmpxchg(&s->irq.state,
					PANTHOR_SUBSYS_IRQ_STATE_ACTIVE,
					PANTHOR_SUBSYS_IRQ_STATE_PROCESSING);
		if (old_state != PANTHOR_SUBSYS_IRQ_STATE_ACTIVE)
			return IRQ_NONE;
		gpu_write(s->iomem, AM_IRQ_MASK, 0);
	}

	if (panthor_am_has_multi_partition(&s->props)) {
		WARN_ON(irq_status & IRQ_INVALID_AW);
		gpu_write(s->iomem, AM_IRQ_CLEAR, IRQ_INVALID_AW);
	}

	irq_status &= IRQ_MESSAGE_MASK;

	for_each_set_bit(aw_id, &irq_status, MAX_AW_COUNT)
		rg_read_incoming_message(rg, aw_id);

	queue_work(rg->wq, &rg->msg_process_work);

	scoped_guard(spinlock_irqsave, &s->irq.mask_lock) {
		enum panthor_subsystem_irq_state old_state;

		old_state = atomic_cmpxchg(&s->irq.state,
					PANTHOR_SUBSYS_IRQ_STATE_PROCESSING,
					PANTHOR_SUBSYS_IRQ_STATE_ACTIVE);
		if (old_state == PANTHOR_SUBSYS_IRQ_STATE_PROCESSING)
			gpu_write(s->iomem, AM_IRQ_MASK, s->irq.mask);
	}

	return IRQ_HANDLED;
}

static void resource_group_irq_suspend(struct panthor_subsystem *s)
{
	scoped_guard(spinlock_irqsave, &s->irq.mask_lock) {
		atomic_set(&s->irq.state, PANTHOR_SUBSYS_IRQ_STATE_SUSPENDING);
		gpu_write(s->iomem, AM_IRQ_MASK, 0);
	}
	synchronize_irq(s->irq.num);
	atomic_set(&s->irq.state, PANTHOR_SUBSYS_IRQ_STATE_SUSPENDED);
}

static void resource_group_irq_resume(struct panthor_subsystem *s)
{
	guard(spinlock_irqsave)(&s->irq.mask_lock);

	atomic_set(&s->irq.state, PANTHOR_SUBSYS_IRQ_STATE_ACTIVE);
	gpu_write(s->iomem, AM_IRQ_MASK, s->irq.mask);
}

static int panthor_resource_group_runtime_idle(struct device *dev)
{
	struct panthor_subsystem *s = dev_get_drvdata(dev);
	u32 status;
	int ret;

	if (!s)
		return 0;

	ret = read_poll_timeout(gpu_read, status,
				(status & IRQ_MESSAGE_MASK) == 0,
				WAIT_SUSPEND_POLL_DELAY_US,
				RESOURCE_GROUP_IDLE_TIMEOUT_US, false, s->iomem,
				AM_IRQ_RAWSTAT);
	if (ret)
		dev_dbg(dev, "Runtime suspend deferred");

	trace_panthor_arbitration_pm_idle(dev, ret);

	return ret;
}

static int panthor_resource_group_runtime_suspend(struct device *dev)
{
	struct panthor_subsystem *s = dev_get_drvdata(dev);
	int ret;

	if (!s)
		return 0;

	trace_panthor_arbitration_pm_suspend_guard(dev);

	ret = panthor_resource_group_runtime_idle(dev);
	if (ret)
		return ret;

	resource_group_irq_suspend(s);

	return 0;
}

static int panthor_resource_group_suspend(struct device *dev)
{
	struct panthor_subsystem *s = dev_get_drvdata(dev);

	if (!s)
		return 0;

	trace_panthor_arbitration_pm_suspend_guard(dev);

	resource_group_irq_suspend(s);

	return 0;
}

static int panthor_resource_group_resume(struct device *dev)
{
	struct panthor_subsystem *s = dev_get_drvdata(dev);
	struct panthor_resource_group *rg;

	if (!s)
		return 0;

	trace_panthor_arbitration_pm_resume_guard(dev);

	rg = s->priv;

	resource_group_irq_resume(s);

	queue_work(rg->wq, &rg->msg_process_work);
	queue_work(rg->wq, &rg->msg_retry_work);
	panthor_subsystem_runtime_mark_last_busy(s);

	return 0;
}

static void panthor_resource_group_term(struct panthor_subsystem *s)
{
	struct panthor_resource_group *rg = s->priv;

	cancel_work_sync(&rg->msg_process_work);
	cancel_work_sync(&rg->msg_retry_work);

	panthor_subsystem_runtime_resume_and_get(s);

	resource_group_irq_suspend(s);

	panthor_subsystem_runtime_put(s);
}

static const struct panthor_subsystem_ops sops = {
	.runtime_resume = panthor_resource_group_resume,
	.runtime_suspend = panthor_resource_group_runtime_suspend,
	.runtime_idle = panthor_resource_group_runtime_idle,
	.suspend = panthor_resource_group_suspend,
	.resume = panthor_resource_group_resume,
	.term = panthor_resource_group_term,
};

int panthor_resource_group_init(struct panthor_subsystem *s)
{
	struct panthor_resource_group *priv;
	int ret;

	priv = devm_kzalloc(s->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->s = s;

	priv->wq = alloc_ordered_workqueue("%s-wq", 0, dev_name(s->dev));
	INIT_WORK(&priv->msg_process_work, rg_process_messages);
	INIT_WORK(&priv->msg_retry_work, rg_retry_messages);

	/* Initialize AW specific data */
	for (int i = 0; i < MAX_AW_COUNT; i++) {
		struct rg_aw_data *data = &priv->aw_data[i];
		struct rg_aw_msg *msg = &data->msg;

		mutex_init(&data->mutex);
		spin_lock_init(&msg->lock);
		INIT_KFIFO(msg->recv_fifo);
		INIT_KFIFO(msg->send_fifo);
	}

	s->irq.mask = RESOURCE_GROUP_IRQ_MASK;
	spin_lock_init(&s->irq.mask_lock);

	ret = devm_request_irq(s->dev, s->irq.num,
			       resource_group_irq_raw_handler,
			       s->irq.flags | IRQF_SHARED,
			       "panthor-partition-control-irq", s);
	if (ret)
		return ret;

	ret = panthor_subsystem_runtime_resume_and_get(s);
	if (ret)
		return ret;
	panthor_subsystem_set_active(s);

	priv->max_shader_count = panthor_resource_group_get_max_shader_count(s);
	priv->max_nx_count = panthor_resource_group_get_max_nx_count(s);
	/* Check if there are any pending messages. */
	ret = rg_initialize_communication(priv);
	if (ret)
		goto out_runtime_put;

	resource_group_irq_resume(s);

	/* Once IRQs are enabled, start sending out INIT messages. */
	rg_initialize_handshake(priv);

out_runtime_put:
	panthor_subsystem_runtime_put(s);

	if (ret)
		return ret;

	s->ops = &sops;
	s->priv = priv;

	return 0;
}

void panthor_resource_group_set_arbiter(struct panthor_subsystem *s, struct panthor_arbiter *arb)
{
	struct panthor_resource_group *rg = s->priv;

	rg->arb = arb;
}

/*
 * This is unsed at the moment (see blurb in resource_interface_init()), but
 * when we fix it, we should get the resource_group_ops via this interface.
 */
struct resource_group_ops *panthor_resource_group_get_rg_ops(struct panthor_subsystem *s)
{
	struct panthor_resource_group *rg = s->priv;

	return &rg->rg_ops;
}

u32 panthor_resource_group_get_partition_mask(struct panthor_subsystem *s)
{
	u32 mask = 0x1;
	int ret;

	ret = panthor_subsystem_runtime_resume_and_get(s);
	if (ret) {
		dev_err(s->dev, "Failed to runtime resume device: %d", ret);
		return 0;
	}

	if (panthor_am_has_multi_partition(&s->props))
		mask = gpu_read(s->iomem, AM_PARTITION_MASK);

	panthor_subsystem_runtime_put(s);
	return mask;
}

u32 panthor_resource_group_get_aw_mask(struct panthor_subsystem *s)
{
	u8 num_aws = AM_UNIT_FEATURES_ACCESS_WINDOWS(s->props.am_unit_features);
	u32 mask = GENMASK(num_aws - 1, 0);
	int ret;

	ret = panthor_subsystem_runtime_resume_and_get(s);
	if (ret) {
		dev_err(s->dev, "Failed to runtime resume device: %d", ret);
		return 0;
	}

	if (panthor_am_has_multi_partition(&s->props))
		mask = gpu_read(s->iomem, AM_AW_MASK);

	panthor_subsystem_runtime_put(s);
	return mask;
}


u32 panthor_resource_group_get_slice_mask(struct panthor_subsystem *s)
{
	u32 mask = 0x1;
	int ret;

	ret = panthor_subsystem_runtime_resume_and_get(s);
	if (ret) {
		dev_err(s->dev, "Failed to runtime resume device: %d", ret);
		return 0;
	}

	if (panthor_am_has_multi_partition(&s->props))
		mask = gpu_read(s->iomem, AM_SLICE_MASK);


	panthor_subsystem_runtime_put(s);

	return mask;
}

static u64 resource_group_get_slices_core_mask(struct panthor_subsystem *s)
{
	u64 mask;
	int ret;

	ret = panthor_subsystem_runtime_resume_and_get(s);
	if (ret) {
		dev_err(s->dev, "Failed to runtime resume device: %d", ret);
		return 0;
	}

	mask = gpu_read64(s->iomem, AM_SLICE_CORES);

	panthor_subsystem_runtime_put(s);
	return mask;
}

static u32 resource_group_get_shader_slice_count(u64 slice_counts, u32 slice_idx)
{
	return AM_SLICE_CORES_GET(slice_counts, slice_idx);
}

static u32 resource_group_get_nx_slice_count(u64 slice_counts, u32 slice_idx)
{
	return FIELD_GET(GENMASK(7, 0), slice_counts >> (slice_idx * 8));
}

u8 panthor_resource_group_get_slice_shader_count(struct panthor_subsystem *s, u32 slice_idx)
{
	u32 core_mask_stride;
	u32 ncores;

	/*
	 * We don't have the necessary registers to compute this for
	 * non-multipartition GPUs. Just return zero.
	 */
	if (!panthor_am_has_multi_partition(&s->props))
		return 0;

	ncores = resource_group_get_shader_slice_count(resource_group_get_slices_core_mask(s),
						       slice_idx);
	core_mask_stride = panthor_resource_group_get_slice_stride(s);
	if (!ncores)
		return 0;

	if (ncores > core_mask_stride) {
		dev_warn(s->dev,
			 "Number of cores (%u) exceeds stride (%u).",
			 ncores, core_mask_stride);
		ncores = core_mask_stride;
	}

	return ncores;
}

u8 panthor_resource_group_get_slice_nx_count(struct panthor_subsystem *s, u32 slice_idx)
{
	if (!panthor_am_has_multi_partition(&s->props))
		return 0;

	return resource_group_get_nx_slice_count(nx_per_slice, slice_idx);
}

static u8 resource_group_get_max_contiguous_count(u32 slice_mask, u64 slice_counts,
						  u32 (*get_slice_count)(u64 slice_counts,
									 u32 slice_idx))
{
	u32 max_core_count = 0;
	u32 current_core_count = 0;
	u32 slice_idx;
	u32 max_count;

	for (slice_idx = 0; slice_idx < AM_SLICE_MASK_SIZE; slice_idx++) {
		u32 ncores;

		if (!(slice_mask & BIT(slice_idx))) {
			max_core_count = max(max_core_count, current_core_count);
			current_core_count = 0;

			continue;
		}

		ncores = get_slice_count(slice_counts, slice_idx);
		current_core_count += ncores;
	}

	max_count = max(max_core_count, current_core_count);
	WARN_ON(max_count > U8_MAX);
	return (u8)max_count;
}

static u8 panthor_resource_group_get_max_shader_count(struct panthor_subsystem *s)
{
	if (!panthor_am_has_multi_partition(&s->props))
		return 0;

	return resource_group_get_max_contiguous_count(panthor_resource_group_get_slice_mask(s),
						       resource_group_get_slices_core_mask(s),
						       resource_group_get_shader_slice_count);
}

static u8 panthor_resource_group_get_max_nx_count(struct panthor_subsystem *s)
{
	if (!panthor_am_has_multi_partition(&s->props))
		return 0;

	return resource_group_get_max_contiguous_count(panthor_resource_group_get_slice_mask(s),
						       nx_per_slice,
						       resource_group_get_nx_slice_count);
}

u8 panthor_resource_group_get_slice_stride(struct panthor_subsystem *s)
{
	u64 features;
	int ret;

	ret = panthor_subsystem_runtime_resume_and_get(s);
	if (ret) {
		dev_err(s->dev, "Failed to runtime resume device: %d", ret);
		return 0;
	}

	features =  gpu_read64(s->iomem, AM_SLICE_FEATURES);

	panthor_subsystem_runtime_put(s);
	return AM_SLICE_FEATURES_CORE_MASK_STRIDE(features);
}

static bool panthor_resource_group_needs_gpu_stop(struct rg_aw_data *aw_data)
{
	guard(mutex)(&aw_data->mutex);
	/*
	 * With AM, we do not support requesting the GPU via the INIT
	 * operation. The closest we can approximate the scenario is to
	 * immediately send stop on GPU_GRANT, at which point, the
	 * arbiter itself can request it to stop.
	 *
	 * As such there is no need to support the posthandshake_stop
	 * scenario from G78-AE. We should just exit.
	 */
	return (aw_data->state != HANDSHAKE_INIT);
}

void panthor_resource_group_send_gpu_stop(struct panthor_subsystem *s, u32 aw_id)
{
	struct panthor_resource_group *rg = s->priv;
	struct rg_aw_data *aw_data = &rg->aw_data[aw_id];
	u64 message;
	int ret;

	ret = panthor_subsystem_runtime_resume_and_get(s);
	if (ret) {
		dev_err(s->dev, "Failed to runtime resume device: %d", ret);
		return;
	}

	if (!panthor_resource_group_needs_gpu_stop(aw_data))
		goto out_runtime_put;

	arb_vm_gpu_stop_build_msg(&message);
	rg_send_message(rg, aw_id, message);

out_runtime_put:
	panthor_subsystem_runtime_put(s);
}
