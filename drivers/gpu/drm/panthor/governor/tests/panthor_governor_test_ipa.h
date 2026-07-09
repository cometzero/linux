/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_TEST_IPA_H_
#define _PANTHOR_GOVERNOR_TEST_IPA_H_

struct kunit;

void test_panthor_governor_ipa_valid_poll_interval(struct kunit *test);
void test_panthor_governor_ipa_control_setup(struct kunit *test);
void test_panthor_governor_ipa_control_util_fixed(struct kunit *test);
void test_panthor_governor_ipa_control_util_aw_switch_partial(struct kunit *test);
void test_panthor_governor_ipa_control_util_aw_switch_partial_without_active(struct kunit *test);
void test_panthor_governor_ipa_control_util_protected_mode(struct kunit *test);
void test_panthor_governor_ipa_control_util_protected_mode_with_active(struct kunit *test);
void test_panthor_governor_ipa_control_util_protected_mode_with_switch(struct kunit *test);
void test_panthor_governor_ipa_control_util_protected_mode_with_active_switch(struct kunit *test);
void test_panthor_governor_ipa_control_util_gpu_reset(struct kunit *test);
void test_panthor_governor_ipa_control_util_am_reset(struct kunit *test);

#endif /* _PANTHOR_GOVERNOR_TEST_IPA_H_ */
