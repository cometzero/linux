// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "tests/panthor_kunit_helpers.h"

int panthor_mock_props_init(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_props *props;

	props = kunit_kzalloc(test, sizeof(*props), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, props);
	ptdev->props = props;

	props->mmu_va_bits = 48;
	props->mmu_pa_bits = 40;
	props->mmu_as_count = 8;

	return 0;
}
