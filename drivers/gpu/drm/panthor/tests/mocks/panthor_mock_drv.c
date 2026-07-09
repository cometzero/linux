// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>
#include <kunit/visibility.h>

#include <linux/workqueue.h>

#include <drm/drm_kunit_helpers.h>

#include "tests/panthor_kunit_helpers.h"

struct drm_driver *panthor_mock_drv_alloc_driver(struct kunit *test, struct device *dev)
{
	struct drm_driver *driver;

	driver = devm_kzalloc(dev, sizeof(*driver), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, driver);

	driver->driver_features = DRIVER_RENDER | DRIVER_GEM | DRIVER_SYNCOBJ |
			DRIVER_SYNCOBJ_TIMELINE | DRIVER_GEM_GPUVA;
	driver->fops = &panthor_drm_driver_fops;

	return driver;
}

int panthor_mock_drv_panthor_open(struct kunit *test, struct drm_file *file)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ptdev);

	return panthor_open(&ptdev->base, file);
}

void panthor_mock_drv_drain_cleanup(void)
{
	drain_workqueue(panthor_cleanup_wq);
}
