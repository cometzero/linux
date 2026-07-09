/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_TEST_H_
#define _PANTHOR_GOVERNOR_TEST_H_

#define PANTHOR_GOVERNOR_REG_SIZE (0x2000)

#define GPU_GOVERNOR_TEST_SUITE "GPU_GOVERNOR"
#define GPU_GOVERNOR_TEST_SUITE_CUSTOM_OVERLAY "GPU_GOVERNOR_CUSTOM_OVERLAY"

#define PANTHOR_GOVERNOR_COMPATIBLE "panthor-governor-test"

#define TEST_THERMAL_SENSOR_NAME "test_thermal_sensor"
#define TEST_THERMAL_SENSOR_COMPATIBLE "thermal-sensor-test"
#define THERMAL_ZONE0_NAME "GPU_THERMAL_ZONE_0"

#define TEST_CLOCK_FLEX_NAME "test_gpu_clock_flex"
#define TEST_CLOCK_FLEX_COMPATIBLE "test-flex-clock"

#define TEST_REGULATOR_FLEX_NAME "test_gpu_regulator_flex"
#define TEST_REGULATOR_FLEX_COMPATIBLE "test-flex-regulator"

#endif /* _PANTHOR_GOVERNOR_TEST_H_ */
