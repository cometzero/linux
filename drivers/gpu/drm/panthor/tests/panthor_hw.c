// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "panthor_kunit_helpers.h"

static int hw_test_init(struct kunit *test)
{
	int ret;

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_mock_props_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

struct bind_hw_device_test_case {
	const char *name;
	const u64 gpu_id;
	const struct panthor_hw *expected;
};

const struct bind_hw_device_test_case bind_hw_device_test_cases[] = {
	{
		.name = "32-bit GPU_ID arch_major only",
		.gpu_id = 0xaDEADBEE,
		.expected = &panthor_hw_devices[PANTHOR_ARCH_10_X],
	},
	{
		.name = "32-bit GPU_ID arch_major + arch_minor",
		.gpu_id = 0xc8DEADBE,
		.expected = &panthor_hw_devices[PANTHOR_ARCH_12_8],
	},
	{
		.name = "64-bit GPU_ID arch_major + arch_minor",
		.gpu_id = 0x0f08ADBEfDEADBEE,
		.expected = &panthor_hw_devices[PANTHOR_ARCH_15_8],
	},
	{
		.name = "32-bit unknown GPU_ID",
		.gpu_id = 0x0EADBEEF,
		.expected = NULL,
	},
	{
		.name = "64-bit unknown GPU_ID",
		.gpu_id = 0x00ADBEEFfEADBEEF,
		.expected = NULL,
	},
};
KUNIT_ARRAY_PARAM_DESC(test_bind_hw, bind_hw_device_test_cases, name);

static void panthor_hw_test_bind_device(struct kunit *test)
{
	struct bind_hw_device_test_case *test_param =
		(typeof(test_param))(test->param_value);
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	int ret;

	/* set up register values and props for the test */
	panthor_kunit_helper_gpu_id_set(test, test_param->gpu_id);

	ret = panthor_hw_init(ptdev);
	if (test_param->expected != NULL)
		KUNIT_EXPECT_EQ(test, ret, 0);

	KUNIT_EXPECT_PTR_EQ(test, ptdev->hw, test_param->expected);
}

struct gpu_id_expected_values {
	const u8 arch_major;
	const u8 arch_minor;
	const u8 arch_rev;
	const u8 product_major;
	const u8 version_major;
	const u8 version_minor;
	const u8 version_status;
};

struct gpu_id_test_case {
	const char *name;
	const u64 gpu_id;
	const struct gpu_id_expected_values expected;
};

const struct gpu_id_test_case gpu_id_test_cases[] = {
	{
		.name = "32-bit GPU_ID with 4-bit version minor",
		.gpu_id = 0xa8c72031,
		.expected = {
			.arch_major = 0xa,
			.arch_minor = 0x8,
			.arch_rev = 0xc,
			.product_major = 0x7,
			.version_major = 0x2,
			.version_minor = 0x3,
			.version_status = 0x1,
		},
	},
	{
		.name = "32-bit GPU_ID with full 8-bit version minor",
		.gpu_id = 0xa8c72431,
		.expected = {
			.arch_major = 0xa,
			.arch_minor = 0x8,
			.arch_rev = 0xc,
			.product_major = 0x7,
			.version_major = 0x2,
			.version_minor = 0x43,
			.version_status = 0x1,
		},
	},
	{
		.name = "64-bit GPU_ID with 4-bit values",
		.gpu_id = 0x0f080907f0020103,
		.expected = {
			.arch_major = 0xf,
			.arch_minor = 0x8,
			.arch_rev = 0x9,
			.product_major = 0x7,
			.version_major = 0x2,
			.version_minor = 0x1,
			.version_status = 0x3,
		},
	},
	{
		.name = "64-bit GPU_ID with full 8-bit values",
		.gpu_id = 0x1f283947f0526173,
		.expected = {
			.arch_major = 0x1f,
			.arch_minor = 0x28,
			.arch_rev = 0x39,
			.product_major = 0x47,
			.version_major = 0x52,
			.version_minor = 0x61,
			.version_status = 0x73,
		},
	},
};
KUNIT_ARRAY_PARAM_DESC(test_gpu_id, gpu_id_test_cases, name);

static void panthor_hw_test_gpu_id_parsing(struct kunit *test)
{
	struct gpu_id_test_case *test_param = (typeof(test_param))(test->param_value);
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	int ret;

	/* set up register values for the test */
	panthor_kunit_helper_gpu_id_set(test, test_param->gpu_id);

	/* run the test */
	ret = panthor_hw_gpu_id_init(ptdev);
	KUNIT_EXPECT_EQ(test, ret, 0);

	/* check parsed values */
	ret = memcmp(&ptdev->gpu_id, &test_param->expected,
		     sizeof(struct gpu_id_expected_values));
	KUNIT_EXPECT_EQ(test, ret, 0);
}

static struct kunit_case hw_tests[] = {
	KUNIT_CASE_PARAM(panthor_hw_test_gpu_id_parsing, test_gpu_id_gen_params),
	KUNIT_CASE_PARAM(panthor_hw_test_bind_device, test_bind_hw_gen_params),
	{ /* SENTINEL */ },
};

static struct kunit_suite hw_test_suite = {
	.name = "panthor_hw_test",
	.test_cases = hw_tests,
	.init = hw_test_init,
};

kunit_test_suite(hw_test_suite);
