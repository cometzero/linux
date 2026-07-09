// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "panthor_aw.h"
#include "panthor_kunit_helpers.h"

#define TEST_GPU_ID 0x0f080907f0020103

/* Stubbed return values controlled by test */
static bool mock_reset_irq_raised_ret;

static bool test_reset_completed(struct panthor_device *ptdev)
{
	return (ptdev->pwr->pending_reqs & PWR_IRQ_RESET_COMPLETED) == 0;
}

static bool test_reset_irq_raised(struct panthor_device *ptdev)
{
	return mock_reset_irq_raised_ret;
}

struct test_ctx {
	struct panthor_device *ptdev;
	struct panthor_pwr *pwr;
};

static int pwr_reset_gpu_lost_test_init(struct kunit *test)
{
	int ret;
	struct panthor_kunit_context *kunit_ctx;
	struct test_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ctx);

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kunit_ctx = (struct panthor_kunit_context *)test->priv;
	ctx->ptdev = panthor_kunit_helper_get_ptdev(test);
	ctx->pwr = kunit_kzalloc(test, sizeof(*ctx->pwr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->pwr);

	kunit_activate_static_stub(test, reset_completed, test_reset_completed);
	kunit_activate_static_stub(test, reset_irq_raised,
				   test_reset_irq_raised);

	spin_lock_init(&ctx->pwr->reqs_lock);
	init_waitqueue_head(&ctx->pwr->reqs_acked);

	panthor_kunit_helper_gpu_id_set(test, TEST_GPU_ID);

	ret = panthor_hw_init(ctx->ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ctx->ptdev->pwr = ctx->pwr;

	ret = panthor_aw_init(ctx->ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kunit_ctx->test_ctx = ctx;
	return 0;
}

static void test_pwr_reset_timeout_returns_ETIMEDOUT(struct kunit *test)
{
	struct panthor_kunit_context *kunit_ctx =
		(struct panthor_kunit_context *)test->priv;
	struct test_ctx *ctx = (struct test_ctx *)kunit_ctx->test_ctx;
	struct panthor_device *ptdev = ctx->ptdev;
	struct pwr_reset_test_case *test_param =
		(typeof(test_param))(test->param_value);
	int ret;

	/* Simulate wait_event_timeout will fail, should return -ETIMEDOUT */
	mock_reset_irq_raised_ret = false;

	panthor_kunit_helper_window_status_open_set(test);

	ret = panthor_pwr_reset(ptdev, 0);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
}

static void test_pwr_reset_no_gpu_access_returns_ENODEV(struct kunit *test)
{
	struct panthor_kunit_context *kunit_ctx =
		(struct panthor_kunit_context *)test->priv;
	struct test_ctx *ctx = (struct test_ctx *)kunit_ctx->test_ctx;
	struct panthor_device *ptdev = ctx->ptdev;
	struct pwr_reset_test_case *test_param =
		(typeof(test_param))(test->param_value);
	int ret;

	/* Simulate: wait_event_timeout succeeds but GPU is inaccessible */
	ret = panthor_pwr_reset(ptdev, 0);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
}

static struct kunit_case panthor_pwr_gpu_lost_tests[] = {
	KUNIT_CASE(test_pwr_reset_timeout_returns_ETIMEDOUT),
	KUNIT_CASE(test_pwr_reset_no_gpu_access_returns_ENODEV),
	{ /* SENTINEL */ },
};

static struct kunit_suite panthor_pwr_gpu_lost_test_suite = {
	.name = "panthor_pwr_reset_gpu_lost_test",
	.init = pwr_reset_gpu_lost_test_init,
	.test_cases = panthor_pwr_gpu_lost_tests,
};

kunit_test_suite(panthor_pwr_gpu_lost_test_suite);
