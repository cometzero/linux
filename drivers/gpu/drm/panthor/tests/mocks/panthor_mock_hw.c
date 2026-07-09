// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "tests/panthor_kunit_helpers.h"

#include "panthor_device.h"
#include "panthor_hw.h"

int panthor_mock_hw_bind_to_gpu_id(struct kunit *test, u64 gpu_id)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	int ret;

	panthor_kunit_helper_gpu_id_set(test, gpu_id);

	ret = panthor_hw_init(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

static int mock_hw_op_always_passes(struct panthor_device *ptdev)
{
	return 0;
}

static struct panthor_hw dummy_hwdev = {
	.ops = {
		.soft_reset = mock_hw_op_always_passes,
		.l2_power_off = mock_hw_op_always_passes,
		.l2_power_on = mock_hw_op_always_passes,
	},
};

int panthor_mock_hw_init(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);

	ptdev->hw = &dummy_hwdev;

	return 0;
}
