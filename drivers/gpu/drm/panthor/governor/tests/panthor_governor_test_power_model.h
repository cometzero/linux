/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_TEST_POWER_MODEL_H_
#define _PANTHOR_GOVERNOR_TEST_POWER_MODEL_H_

struct kunit;

void test_panthor_governor_power_model_init(struct kunit *test);
void test_panthor_governor_power_model_init_no_device_tree(struct kunit *test);
void test_panthor_governor_power_model_init_ipa_model(struct kunit *test);
void test_panthor_governor_power_model_init_missing_entry(struct kunit *test);
void test_panthor_governor_power_model_init_missing_regulator(struct kunit *test);
void test_panthor_governor_power_model_init_missing_threshold_cycles(struct kunit *test);
void test_panthor_governor_power_model_init_missing_thermal_zones(struct kunit *test);
void test_panthor_governor_power_model_init_with_gpu_active(struct kunit *test);
void test_panthor_governor_power_model_init_excess_ipa_counters(struct kunit *test);
void test_panthor_governor_power_model_init_duplicate_ipa_counters(struct kunit *test);
void test_panthor_governor_power_model_ipa_model_output(struct kunit *test);
void test_panthor_governor_power_model_cooling_device(struct kunit *test);

#endif /* _PANTHOR_GOVERNOR_TEST_POWER_MODEL_H_ */
