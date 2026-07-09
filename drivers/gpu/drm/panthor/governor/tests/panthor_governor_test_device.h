/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_TEST_DEVICE_H_
#define _PANTHOR_GOVERNOR_TEST_DEVICE_H_

struct kunit;

void test_panthor_governor_device_init_term(struct kunit *test);
void test_panthor_governor_device_register_unregister(struct kunit *test);
void test_panthor_governor_device_register_unregister_ext_core_mask_func(struct kunit *test);
void test_panthor_governor_device_current_frequency(struct kunit *test);
void test_panthor_governor_device_status_target_runtime_suspended(struct kunit *test);
void test_panthor_governor_device_target(struct kunit *test);

#endif /* _PANTHOR_GOVERNOR_TEST_DEVICE_H_ */
