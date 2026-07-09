// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "panthor_kunit_helpers.h"

#define GPU_ID_v15 0x0f080907f0020103
#define TEST_MAX_SHADER_COUNT 4
#define TEST_MAX_NX_COUNT 4

struct panthor_aw_test_data {
	bool clear_msg_status;
	bool open_window_on_gpu_request;
	bool skip_no_ack_init_msg;
	int irq;
	uint8_t last_msg_id;
};

static void set_irq_window_rawstat(struct kunit *test, u32 value, u32 mask)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;

	panthor_kunit_helper_irq_rawstat_set(test, priv->irq, value, mask);
}

static void test_write_to_incoming_message(struct kunit *test, u64 payload)
{
	panthor_kunit_helper_reg_set(test, AM_INCOMING_MESSAGE0, lower_32_bits(payload));
	panthor_kunit_helper_reg_set(test, AM_INCOMING_MESSAGE1, upper_32_bits(payload));
	set_irq_window_rawstat(test, WINDOW_IRQ_MESSAGE, WINDOW_IRQ_MESSAGE);
}

static void send_arb_vm_init(struct kunit *test, u8 ack, u8 version,
			     u8 max_shader_count, u8 max_nx_count)
{
	u64 msg_payload = 0;
	int res = 0;

	res = arb_vm_init_build_msg(ack, version, &msg_payload);
	if (res)
		return;

	if (version >= ARB_VM_PROTOCOL_V3) {
		res = set_msg_max_counts(max_shader_count, max_nx_count,
					 &msg_payload);
		if (res)
			return;
	}
	test_write_to_incoming_message(test, msg_payload);
}

static int send_arb_vm_gpu_stop(struct panthor_device *ptdev)
{
	u64 msg_payload = 0;
	int res = arb_vm_gpu_stop_build_msg(&msg_payload);
	struct kunit *test = ptdev->test;

	if (res)
		return -1;

	test_write_to_incoming_message(test, msg_payload);
	return 0;
}

static void rg_read_incoming_msg(struct kunit *test, u64 msg)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;
	u8 msg_id;
	u8 recv_ack;
	u8 recv_version;

	if (get_msg_id(&msg, &msg_id))
		return;
	switch (msg_id) {
	case VM_ARB_INIT:
		kunit_info(test, "RG VM_ARB_INIT received");
		if (get_msg_init_ack(&msg, &recv_ack))
			break;
		if (recv_ack) {
			if (get_msg_protocol_version(&msg, &recv_version))
				break;
			/* validate init */
			KUNIT_ASSERT_EQ(test, recv_version > CURRENT_VERSION, false);
			KUNIT_ASSERT_EQ(test, recv_version < MIN_SUPPORTED_VERSION, false);
		} else {
			if (priv->skip_no_ack_init_msg)
				send_arb_vm_init(test, VM_ARB_INIT_NO_ACK, CURRENT_VERSION,
						 TEST_MAX_SHADER_COUNT,
						 TEST_MAX_NX_COUNT);
			else
				send_arb_vm_init(test, VM_ARB_INIT_ACK, CURRENT_VERSION,
						 TEST_MAX_SHADER_COUNT,
						 TEST_MAX_NX_COUNT);
		}
		break;
	case VM_ARB_GPU_REQUEST:
		kunit_info(test, "RG VM_ARB_GPU_REQUEST received");
		if (priv->open_window_on_gpu_request)
			set_irq_window_rawstat(test,
				WINDOW_IRQ_WINDOW_OPENED, WINDOW_IRQ_WINDOW_OPENED);
		break;
	case VM_ARB_GPU_STOPPED:
		kunit_info(test, "RG VM_ARB_GPU_STOPPED received");
		break;
	default:
		kunit_info(test, "RG unknown msg 0x%llx", msg);
		break;
	}
	priv->last_msg_id = msg_id;
}

/* RG messages handler */
static void msg_rg_on_write(struct kunit *test, u32 reg, const u32 val)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;
	static u64 val64;

	switch (reg) {
	case AM_OUTGOING_MESSAGE0:
		panthor_kunit_helper_reg_set(test, AM_OUTGOING_MESSAGE_STATUS, 1);
		break;
	case AM_OUTGOING_MESSAGE1:
		val64 = ((u64)val << 32) | val64;
		rg_read_incoming_msg(test, val64);

		if (priv->clear_msg_status)
			panthor_kunit_helper_reg_set(test, AM_OUTGOING_MESSAGE_STATUS, 0);
		break;
	}
	val64 = (u64)val;
}

static void test_panthor_aw_suspend_work(struct work_struct *work)
{
	struct panthor_aw *aw = container_of(work, struct panthor_aw, suspend_work);
	struct panthor_device *ptdev = aw->ptdev;

	panthor_aw_suspend(ptdev);
}

static int aw_test_init(struct kunit *test)
{
	struct panthor_kunit_context *ctx;
	struct panthor_device *ptdev;
	struct panthor_aw *aw;
	struct panthor_aw_test_data *priv;
	int ret;
	struct panthor_irq_config irq_config = {
		.handler = panthor_aw_irq_raw_handler,
		.regs.clear = WINDOW_INT_BASE + WINDOW_INT_CLEAR,
		.regs.rawstat = WINDOW_INT_BASE + WINDOW_INT_RAWSTAT,
		.regs.status = WINDOW_INT_BASE + WINDOW_INT_STAT,
		.regs.mask = WINDOW_INT_BASE + WINDOW_INT_MASK,
	};

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ctx = (typeof(ctx))test->priv;

	ptdev = panthor_kunit_helper_get_ptdev(test);

	aw = drmm_kzalloc(&ptdev->base, sizeof(*aw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, aw);
	aw->ptdev = ptdev;

	init_waitqueue_head(&aw->waitqueue);
	atomic_set(&aw->aw_state, PANTHOR_AW_STATE_INIT);
	ptdev->aw = aw;

	spin_lock_init(&aw->msg_lock);
	INIT_KFIFO(aw->msg_fifo);
	INIT_WORK(&aw->msg_work, panthor_aw_msg_retry_work);
	INIT_WORK(&aw->suspend_work, panthor_aw_suspend_work);

	aw->wq = alloc_ordered_workqueue("panthor-aw-wq", 0);
	KUNIT_ASSERT_EQ(test, ret, 0);

	panthor_kunit_helper_gpu_id_set(test, GPU_ID_v15);

	ret = panthor_hw_init(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_mock_props_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	priv = kunit_kzalloc(test, sizeof(*priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	panthor_kunit_helper_irq_init(test, 1);
	irq_config.userdata = &aw->irq;
	priv->irq = panthor_kunit_helper_irq_register_handler(test, &irq_config);

	priv->clear_msg_status = true;
	priv->skip_no_ack_init_msg = false;

	ctx->priv = priv;

	/* register the OUTGOING WINDOW handler */
	panthor_kunit_helper_set_gpu_write_handler(test,
		AM_OUTGOING_MESSAGE0, AM_OUTGOING_MESSAGE1 + 4,
		msg_rg_on_write);

	/* prepare all irq fields */
	aw->irq.ptdev = ptdev;
	aw->irq.mask = AW_INTERRUPTS_MASK;
	spin_lock_init(&aw->irq.mask_lock);
	panthor_aw_irq_resume(&aw->irq);

	return 0;
}

static void aw_test_exit(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_aw *aw = ptdev->aw;

	cancel_work(&aw->msg_work);
	cancel_work(&aw->suspend_work);
}

static void test_aw_msg_retry_sequence(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_aw *aw = ptdev->aw;
	bool val;

	/* setting OUTGOING_MESSAGE_STATUS will force to queue the message */
	panthor_kunit_helper_reg_set(test, AM_OUTGOING_MESSAGE_STATUS, 1);

	panthor_aw_send_handshake(ptdev, VM_ARB_INIT_NO_ACK, CURRENT_VERSION);

	/* wait for fifo to be filled */
	read_poll_timeout(kfifo_is_empty, val, val == false,
		POLL_DELAY_US, QUICK_POLL_TIMEOUT_US, false, &aw->msg_fifo);

	panthor_kunit_helper_reg_set(test, AM_OUTGOING_MESSAGE_STATUS, 0);

	/* wait for message to be consumed */
	read_poll_timeout(kfifo_is_empty, val, val == true,
		POLL_DELAY_US, QUICK_POLL_TIMEOUT_US, true, &aw->msg_fifo);

	/* wait for PANTHOR_AW_STATE_READY */
	KUNIT_ASSERT_EQ(test,
		panthor_aw_wait_state(ptdev, PANTHOR_AW_STATE_READY, QUICK_POLL_TIMEOUT_MS), 0);
}

static void test_aw_init_gpu_request(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_aw *aw = ptdev->aw;
	int ret;

	/* prevent from autoclearing the AM_OUTGOING_MESSAGE_STATUS register */
	priv->clear_msg_status = false;
	priv->open_window_on_gpu_request = false;

	/* setting OUTGOING_MESSAGE_STATUS will force to queue the message */
	panthor_kunit_helper_reg_set(test, AM_OUTGOING_MESSAGE_STATUS, 1);

	panthor_aw_send_handshake(ptdev, VM_ARB_INIT_NO_ACK, CURRENT_VERSION);
	KUNIT_ASSERT_EQ(test, kfifo_is_empty(&aw->msg_fifo), false);

	/* aw_state is not yet set to PANTHOR_AW_STATE_READY
	 * panthor_aw_request_gpu will send another VM_ARB_INIT
	 * and return ETIMEDOUT
	 */
	panthor_aw_irq_resume(&aw->irq);
	ret = panthor_aw_request_gpu(ptdev);
	KUNIT_ASSERT_EQ(test, ret, -ETIMEDOUT);

	/* clear the MESSAGE_STATUS register to flush the fifo */
	panthor_kunit_helper_reg_set(test, AM_OUTGOING_MESSAGE_STATUS, 0);
	priv->clear_msg_status = true;

	kunit_info(test, "wait for PANTHOR_AW_STATE_READY");
	/* wait for PANTHOR_AW_STATE_READY */
	KUNIT_ASSERT_EQ(test,
		panthor_aw_wait_state(ptdev,
			PANTHOR_AW_STATE_READY, GPU_REQUEST_TIMEOUT_MS),
		0);
	cancel_work_sync(&aw->msg_work);
}

static int send_handshake(struct panthor_device *ptdev)
{
	panthor_aw_send_handshake(ptdev, VM_ARB_INIT_NO_ACK, CURRENT_VERSION);
	return 0;
}

static int close_window(struct panthor_device *ptdev)
{
	set_irq_window_rawstat(ptdev->test, WINDOW_IRQ_WINDOW_CLOSED, WINDOW_IRQ_WINDOW_CLOSED);
	return 0;
}

struct panthor_aw_state_expected_values {
	const int force_fn_ret;
	const bool fail;
	const enum aw_states state;
};

struct panthor_aw_state_test_case {
	const char *name;
	const enum aw_states from_state;
	const bool open_window_on_gpu_request;
	int (*force_transition)(struct panthor_device *ptdev);
	const struct panthor_aw_state_expected_values expected;
};

static const struct panthor_aw_state_test_case test_aw_state_test_cases[] = {
	{
		.name = "PANTHOR_AW_STATE_INIT -> PANTHOR_AW_STATE_READY",
		.from_state = PANTHOR_AW_STATE_INIT,
		.open_window_on_gpu_request = true,
		.force_transition = send_handshake,
		.expected = {
			.state = PANTHOR_AW_STATE_READY,
			.force_fn_ret = 0,
			.fail = false,
		}
	},
	{
		.name = "PANTHOR_AW_STATE_READY -> PANTHOR_AW_STATE_GPU_GRANTED",
		.from_state = PANTHOR_AW_STATE_READY,
		.open_window_on_gpu_request = true,
		.force_transition = panthor_aw_request_gpu,
		.expected = {
			.state = PANTHOR_AW_STATE_GPU_GRANTED,
			.force_fn_ret = 0,
			.fail = false,
		}
	},
	{
		.name = "PANTHOR_AW_STATE_GPU_GRANTED -> PANTHOR_AW_STATE_GPU_STOP",
		.from_state = PANTHOR_AW_STATE_GPU_GRANTED,
		.open_window_on_gpu_request = true,
		.force_transition = send_arb_vm_gpu_stop,
		.expected = {
			.state = PANTHOR_AW_STATE_GPU_STOP,
			.force_fn_ret = 0,
			.fail = false,
		}
	},
	{
		.name = "PANTHOR_AW_STATE_GPU_STOP -> PANTHOR_AW_STATE_GPU_STOPPED",
		.from_state = PANTHOR_AW_STATE_GPU_STOP,
		.open_window_on_gpu_request = true,
		.force_transition = panthor_aw_suspend,
		.expected = {
			.state = PANTHOR_AW_STATE_GPU_STOPPED,
			.force_fn_ret = 0,
			.fail = false,
		}
	},
	{
		.name = "PANTHOR_AW_STATE_GPU_GRANTED -> PANTHOR_AW_STATE_GPU_STOPPED",
		.from_state = PANTHOR_AW_STATE_GPU_GRANTED,
		.open_window_on_gpu_request = true,
		.force_transition = panthor_aw_suspend,
		.expected = {
			.state = PANTHOR_AW_STATE_GPU_STOPPED,
			.force_fn_ret = 0,
			.fail = false,
		}
	},
	{
		.name = "PANTHOR_AW_STATE_GPU_STOPPED -> gpu_request -> TIMEOUT",
		.from_state = PANTHOR_AW_STATE_GPU_STOPPED,
		.open_window_on_gpu_request = true,
		.force_transition = panthor_aw_request_gpu,
		.expected = {
			.state = PANTHOR_AW_STATE_GPU_GRANTED,
			.force_fn_ret = -ETIMEDOUT,
			.fail = true,
		}
	},
	{
		.name = "PANTHOR_AW_STATE_READY -> gpu_request -> TIMEOUT",
		.from_state = PANTHOR_AW_STATE_READY,
		.open_window_on_gpu_request = false,
		.force_transition = panthor_aw_request_gpu,
		.expected = {
			.state = PANTHOR_AW_STATE_GPU_GRANTED,
			.force_fn_ret = -ETIMEDOUT,
			.fail = true,
		}
	},
	{
		.name = "PANTHOR_AW_STATE_GPU_STOPPED -> PANTHOR_AW_STATE_READY",
		.from_state = PANTHOR_AW_STATE_GPU_STOPPED,
		.open_window_on_gpu_request = true,
		.force_transition = close_window,
		.expected = {
			.state = PANTHOR_AW_STATE_READY,
			.force_fn_ret = 0,
			.fail = false,
		}
	},
};
KUNIT_ARRAY_PARAM_DESC(test_aw_state_transactions, test_aw_state_test_cases, name);

static void test_aw_state_transactions(struct kunit *test)
{
	struct panthor_aw_state_test_case *test_param = (typeof(test_param))(test->param_value);
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	int res;

	/* clear OUTGOING_MESSAGE_STATUS to not queue msg into kfifo */
	panthor_kunit_helper_reg_set(test, AM_OUTGOING_MESSAGE_STATUS, 0);
	priv->open_window_on_gpu_request = test_param->open_window_on_gpu_request;

	atomic_set(&ptdev->aw->aw_state, test_param->from_state);
	KUNIT_EXPECT_EQ(test,
		test_param->force_transition(ptdev),
		test_param->expected.force_fn_ret);

	/* wait for proper state */
	res = panthor_aw_wait_state(ptdev, test_param->expected.state,
		QUICK_POLL_TIMEOUT_MS);
	if (test_param->expected.fail)
		KUNIT_ASSERT_NE(test, res, 0);
	else
		KUNIT_ASSERT_EQ(test, res, 0);
}

static void test_aw_init_no_ack(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);

	/* force RG to send a ARB_VM_INIT response without ACK */
	priv->clear_msg_status = true;
	priv->skip_no_ack_init_msg = true;

	atomic_set(&ptdev->aw->aw_state, PANTHOR_AW_STATE_INIT);
	panthor_aw_send_handshake(ptdev, VM_ARB_INIT_NO_ACK, CURRENT_VERSION);

	KUNIT_ASSERT_EQ(test,
		panthor_aw_wait_state(ptdev, PANTHOR_AW_STATE_READY, QUICK_POLL_TIMEOUT_MS), 0);
}

static void test_aw_init_ack(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_irq *pirq = &ptdev->aw->irq;

	priv->clear_msg_status = true;
	/* force RG to send a ARB_VM_INIT response with ACK */
	priv->skip_no_ack_init_msg = false;
	atomic_set(&ptdev->aw->aw_state, PANTHOR_AW_STATE_INIT);

	/* restore IRQ MASK for next case */
	panthor_aw_irq_resume(pirq);
	panthor_aw_send_handshake(ptdev, VM_ARB_INIT_NO_ACK, CURRENT_VERSION);

	KUNIT_ASSERT_EQ(test,
		panthor_aw_wait_state(ptdev, PANTHOR_AW_STATE_READY, QUICK_POLL_TIMEOUT_MS), 0);
}

static void test_aw_max_counts(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);

	set_bit(PANTHOR_HW_FEATURE_MULTIPARTITION, ptdev->hw->features);
	priv->clear_msg_status = true;
	priv->skip_no_ack_init_msg = false;
	atomic_set(&ptdev->aw->aw_state, PANTHOR_AW_STATE_INIT);

	panthor_aw_send_handshake(ptdev, VM_ARB_INIT_NO_ACK, CURRENT_VERSION);

	KUNIT_ASSERT_EQ(test,
		panthor_aw_wait_state(ptdev, PANTHOR_AW_STATE_READY, QUICK_POLL_TIMEOUT_MS), 0);
	KUNIT_EXPECT_EQ(test, ptdev->aw->max_shader_count, TEST_MAX_SHADER_COUNT);
	KUNIT_EXPECT_EQ(test, ptdev->aw->max_nx_count, TEST_MAX_NX_COUNT);
}

struct panthor_aw_arb_rst_expected_values {
	const enum aw_states state;
	const u8 msg_id;
	const u32 irq_mask;
};

struct panthor_aw_arb_rst_test_case {
	const char *name;
	const enum aw_states from_state;
	const bool aw_assigned;
	const bool run_resume;
	const u32 timeout_us;
	const struct panthor_aw_arb_rst_expected_values expected;
};

static const struct panthor_aw_arb_rst_test_case test_aw_arb_rst_cases[] = {
	{
		.name = "AW assigned, state = READY -> suspend without STOP msg",
		.from_state = PANTHOR_AW_STATE_READY,
		.aw_assigned = true,
		.run_resume = false,
		.timeout_us = QUICK_POLL_TIMEOUT_US,
		.expected = {
			.state = PANTHOR_AW_STATE_READY,
			.msg_id = VM_ARB_INIT,
			.irq_mask = AW_INTERRUPTS_MASK,
		}
	},
	{
		.name = "AW assigned, state = GRANTED -> suspend with STOP msg",
		.from_state = PANTHOR_AW_STATE_GPU_GRANTED,
		.aw_assigned = true,
		.run_resume = false,
		.timeout_us = GPU_REQUEST_TIMEOUT_MS * 1000,
		.expected = {
			.state = PANTHOR_AW_STATE_GPU_STOPPED,
			.msg_id = VM_ARB_GPU_STOPPED,
			.irq_mask = AW_INTERRUPTS_MASK,
		}
	},
	{
		.name = "AW not assigned, state = GPU_REQUEST -> send GPU_REQUEST msg",
		.from_state = PANTHOR_AW_STATE_GPU_REQUEST,
		.aw_assigned = false,
		.run_resume = true,
		.timeout_us = 2 * GPU_REQUEST_TIMEOUT_MS * 1000,
		.expected = {
			.state = PANTHOR_AW_STATE_READY,
			.msg_id = VM_ARB_GPU_REQUEST,
			.irq_mask = AW_INTERRUPTS_MASK,
		}
	},
};
KUNIT_ARRAY_PARAM_DESC(test_aw_arb_restart, test_aw_arb_rst_cases, name);

static void test_aw_arb_restart(struct kunit *test)
{
	struct panthor_aw_arb_rst_test_case *test_param = (typeof(test_param))(test->param_value);
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_aw_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_irq *pirq = &ptdev->aw->irq;
	enum aw_states aw_state;

	INIT_WORK(&ptdev->aw->suspend_work, test_panthor_aw_suspend_work);

	ptdev->aw->assigned = test_param->aw_assigned;
	panthor_aw_irq_resume(pirq);
	atomic_set(&ptdev->aw->aw_state, test_param->from_state);
	/* simulate Arbiter restart */
	send_arb_vm_init(test, VM_ARB_INIT_NO_ACK, CURRENT_VERSION,
			 TEST_MAX_SHADER_COUNT, TEST_MAX_NX_COUNT);
	if (test_param->run_resume) {
		priv->open_window_on_gpu_request = true;
		panthor_aw_resume(ptdev);
	}

	KUNIT_ASSERT_EQ(test,
		read_poll_timeout(atomic_read, aw_state,
			(aw_state == test_param->expected.state &&
				pirq->mask == test_param->expected.irq_mask &&
				priv->last_msg_id == test_param->expected.msg_id),
			POLL_DELAY_US, test_param->timeout_us, true, &ptdev->aw->aw_state),
		0);

	cancel_work(&ptdev->aw->suspend_work);
}

static struct kunit_case aw_tests[] = {
	KUNIT_CASE(test_aw_msg_retry_sequence),
	KUNIT_CASE_SLOW(test_aw_init_gpu_request),
	KUNIT_CASE_PARAM(test_aw_state_transactions, test_aw_state_transactions_gen_params),
	KUNIT_CASE(test_aw_init_no_ack),
	KUNIT_CASE(test_aw_init_ack),
	KUNIT_CASE(test_aw_max_counts),
	KUNIT_CASE_PARAM(test_aw_arb_restart, test_aw_arb_restart_gen_params),
	{ /* SENTINEL */ },
};

static struct kunit_suite aw_test_suite = {
	.name = "panthor_aw_test",
	.test_cases = aw_tests,
	.init = aw_test_init,
	.exit = aw_test_exit,
};

kunit_test_suite(aw_test_suite);
