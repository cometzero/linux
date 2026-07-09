// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "tests/panthor_kunit_helpers.h"

int panthor_mock_device_init(struct kunit *test)
{
	/*
	 * Add initializers for members within panthor_device that are needed
	 * for testing. (see panthor_device_init() for reference).
	 *
	 * If a considerably high amount of the device initialization routines
	 * are required, we can instead skip parts within panthor_device_init()
	 * based on if CONFIG_DRM_PANTHOR_KUNIT_TEST is enabled and call that
	 * instead.
	 */

	return 0;
}
