// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "panthor_kunit_helpers.h"

#define NUM_GROUPS 4
#define TEST_GPU_ID 0x0f080907f0020103

static int sched_gpu_lost_test_init(struct kunit *test)
{
	int ret;

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_gpu_lost_mock_sched_init(test, NUM_GROUPS);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

static void test_check_groups_status_after_gpu_suspend(struct kunit *test)
{
	struct panthor_kunit_context *kunit_ctx =
		(struct panthor_kunit_context *)test->priv;
	struct panthor_mock_sched_data *ctx =
		(struct panthor_mock_sched_data *)kunit_ctx->sched_data;
	bool *group_unrecoverable = (bool *)kunit_ctx->test_ctx;
	struct panthor_device *ptdev;
	int ret;

	/* Group 1 and 3 are not suspended and have no suspend info */
	for (int i = 0; i < NUM_GROUPS; i++) {
		group_unrecoverable[i] = false;
		if (i % 2 == 0)
			set_suspend_info(ctx, i);
	}

	ptdev = panthor_kunit_helper_get_ptdev(test);
	scoped_guard(mutex, &ptdev->scheduler->lock)
		ret = check_groups_status_after_gpu_suspend(ptdev);

	KUNIT_EXPECT_FALSE(test, ret);

	for (int i = 0; i < NUM_GROUPS; i++)
		KUNIT_EXPECT_EQ(test, group_unrecoverable[i],
				(i == 1 || i == 3));
}

static void test_sched_suspend(struct kunit *test)
{
	struct sched_gpu_lost_test_case *test_param =
		(typeof(test_param))(test->param_value);
	struct panthor_kunit_context *kunit_ctx =
		(struct panthor_kunit_context *)test->priv;
	struct panthor_mock_sched_data *ctx =
		(struct panthor_mock_sched_data *)kunit_ctx->sched_data;
	bool *group_unrecoverable = (bool *)kunit_ctx->test_ctx;
	struct panthor_device *ptdev;
	int ret;

	/* Group 1 and 3 are not suspended and have no suspend info */
	for (int i = 0; i < NUM_GROUPS; i++) {
		group_unrecoverable[i] = false;
		if (i % 2 == 0)
			set_suspend_info(ctx, i);
	}

	panthor_kunit_helper_gpu_id_set(test, TEST_GPU_ID);
	ptdev = panthor_kunit_helper_get_ptdev(test);
	ret = panthor_hw_init(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = panthor_aw_init(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_sched_suspend(ptdev);

	KUNIT_EXPECT_EQ(test, ret, 0);

	for (int i = 0; i < NUM_GROUPS; i++)
		KUNIT_EXPECT_EQ(test, group_unrecoverable[i],
				(i == 1 || i == 3));
}

static struct kunit_case panthor_sched_gpu_lost_tests[] = {
	KUNIT_CASE(test_check_groups_status_after_gpu_suspend),
	KUNIT_CASE(test_sched_suspend),
	{ /* SENTINEL */ },
};

static struct kunit_suite panthor_gpu_lost_sched_test_suite = {
	.name = "panthor_sched_suspend_gpu_lost_test",
	.init = sched_gpu_lost_test_init,
	.test_cases = panthor_sched_gpu_lost_tests,
};

kunit_test_suite(panthor_gpu_lost_sched_test_suite);
