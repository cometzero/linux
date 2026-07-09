// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "panthor_aw.h"
#include "panthor_kunit_helpers.h"

#define TEST_GPU_ID 0x0f080907f0020103

static int gpu_lost_test_init(struct kunit *test)
{
	struct panthor_device *ptdev;
	struct panthor_gpu *gpu;
	struct panthor_irq *pirq;
	int ret;

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ptdev = panthor_kunit_helper_get_ptdev(test);

	gpu = drmm_kzalloc(&ptdev->base, sizeof(*gpu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, gpu);

	spin_lock_init(&gpu->reqs_lock);
	mutex_init(&gpu->cache_flush_lock);
	init_waitqueue_head(&gpu->reqs_acked);
	pirq = &gpu->irq;
	pirq->ptdev = ptdev;
	spin_lock_init(&pirq->mask_lock);
	ptdev->gpu = gpu;

	panthor_kunit_helper_gpu_id_set(test, TEST_GPU_ID);

	ret = panthor_hw_init(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_aw_init(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_mock_props_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

static void panthor_gpu_lost_test_flush_caches_poll_success(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	int ret;

	ret = panthor_gpu_flush_caches(ptdev, 1, 0, 0);
	KUNIT_EXPECT_EQ(test, ret, 0);
}

static void panthor_gpu_lost_test_flush_caches_poll_timeout(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	int ret;

	panthor_kunit_helper_window_status_open_set(test);

	ret = panthor_gpu_flush_caches(ptdev, 1, 0, 0);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
}

static struct kunit_case gpu_lost_tests[] = {
	KUNIT_CASE(panthor_gpu_lost_test_flush_caches_poll_success),
	KUNIT_CASE(panthor_gpu_lost_test_flush_caches_poll_timeout),
	{ /* SENTINEL */ },
};

static struct kunit_suite gpu_lost_test_suite = {
	.name = "panthor_gpu_lost_test",
	.test_cases = gpu_lost_tests,
	.init = gpu_lost_test_init,
};

kunit_test_suite(gpu_lost_test_suite);
