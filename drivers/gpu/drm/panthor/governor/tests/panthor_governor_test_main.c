// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include "panthor_governor_test.h"
#include "panthor_governor_test_device.h"
#include "panthor_governor_test_helpers.h"
#include "panthor_governor_test_ipa.h"
#include "panthor_governor_test_power_model.h"

#include <linux/module.h>
#include <kunit/test.h>

KUNIT_DEFINE_ACTION_WRAPPER(panthor_governor_set_active_fixture_data_wrapper,
							panthor_governor_set_active_fixture_data,
							struct panthor_governor_fixture_data *);
KUNIT_DEFINE_ACTION_WRAPPER(panthor_governor_of_term_wrapper,
							panthor_governor_of_term,
							struct panthor_governor_fixture *);

static int panthor_governor_default_create_fixture(struct kunit *test)
{
	struct panthor_governor_fixture_data *data;
	struct panthor_governor_fixture *fixture;

	data = kunit_kzalloc(test, sizeof(*data), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, data, "Failed to allocate fixture data buffer");

	data->reg = (void __force __iomem *)kunit_kzalloc(test,
		PANTHOR_GOVERNOR_REG_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, data->reg, "Failed to allocate mock register page");

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture, "Failed to allocate fixture buffer");

	panthor_governor_set_active_fixture_data(data);
	kunit_add_action_assert(test, panthor_governor_set_active_fixture_data, NULL);

	KUNIT_ASSERT_TRUE_MSG(test, panthor_governor_of_init(fixture) == 0,
			    "Failed to initialize test OF entry");
	kunit_add_action_assert(test, panthor_governor_of_term, fixture);

	panthor_governor_platform_driver_register(test);

	fixture->data = data;
	data->test = test;
	test->priv = fixture;

	return 0;
}

static struct kunit_case governor_tests[] = {
	KUNIT_CASE(test_panthor_governor_device_init_term),
	KUNIT_CASE(test_panthor_governor_device_register_unregister),
	KUNIT_CASE(test_panthor_governor_device_register_unregister_ext_core_mask_func),
	KUNIT_CASE(test_panthor_governor_device_current_frequency),
	KUNIT_CASE(test_panthor_governor_device_status_target_runtime_suspended),
	KUNIT_CASE(test_panthor_governor_ipa_valid_poll_interval),
	KUNIT_CASE(test_panthor_governor_ipa_control_setup),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_fixed),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_aw_switch_partial),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_aw_switch_partial_without_active),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_protected_mode),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_protected_mode_with_active),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_protected_mode_with_switch),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_protected_mode_with_active_switch),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_gpu_reset),
	KUNIT_CASE(test_panthor_governor_ipa_control_util_am_reset),
	KUNIT_CASE(test_panthor_governor_power_model_init_no_device_tree),
	{}
};

static struct kunit_suite governor_suite = {
	.name = GPU_GOVERNOR_TEST_SUITE,
	.init = panthor_governor_default_create_fixture,
	.test_cases = governor_tests,
};

static int panthor_governor_custom_overlay_create_fixture(struct kunit *test)
{
	struct panthor_governor_fixture_data *data;
	struct panthor_governor_fixture *fixture;

	data = kunit_kzalloc(test, sizeof(*data), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, data, "Failed to allocate fixture data buffer");

	data->reg = (void __force __iomem *)kunit_kzalloc(test,
		PANTHOR_GOVERNOR_REG_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, data->reg, "Failed to allocate mock register page");

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture, "Failed to allocate fixture buffer");

	panthor_governor_set_active_fixture_data(data);
	kunit_add_action_assert(test, panthor_governor_set_active_fixture_data, NULL);

	fixture->data = data;
	data->test = test;
	test->priv = fixture;

	return 0;
}

static struct kunit_case custom_overlay_tests[] = {
	KUNIT_CASE(test_panthor_governor_power_model_init_ipa_model),
	KUNIT_CASE(test_panthor_governor_power_model_init_missing_entry),
	KUNIT_CASE(test_panthor_governor_power_model_init_missing_regulator),
	KUNIT_CASE(test_panthor_governor_power_model_init_missing_threshold_cycles),
	KUNIT_CASE(test_panthor_governor_power_model_init_with_gpu_active),
	KUNIT_CASE(test_panthor_governor_power_model_init_excess_ipa_counters),
	KUNIT_CASE(test_panthor_governor_power_model_init_duplicate_ipa_counters),
	KUNIT_CASE(test_panthor_governor_power_model_init_missing_thermal_zones),
	KUNIT_CASE(test_panthor_governor_power_model_ipa_model_output),
	KUNIT_CASE(test_panthor_governor_power_model_cooling_device),
	KUNIT_CASE(test_panthor_governor_device_target),
	{}
};

static struct kunit_suite custom_overlay_suite = {
	.name = GPU_GOVERNOR_TEST_SUITE_CUSTOM_OVERLAY,
	.init = panthor_governor_custom_overlay_create_fixture,
	.test_cases = custom_overlay_tests,
};

kunit_test_suites(
	&governor_suite,
	&custom_overlay_suite
	);

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_DESCRIPTION("kunit tests for governor");
MODULE_LICENSE("Dual MIT/GPL");
