// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "panthor_kunit_helpers.h"

static int props_test_init(struct kunit *test)
{
	int ret;

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_mock_props_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

struct patch_gpu_id_test_case {
	const char *name;
	const u8 shader_core_count;
	const u64 gpu_features;
	const u64 gpu_id;
	const u64 gpu_id_expected;
	const u8 product_major_expected;
};

const struct patch_gpu_id_test_case patch_gpu_id_test_cases[] = {
	{
		.name = "has_rtu, has_nx, 10 cores, product major version 0",
		.shader_core_count = 10,
		.gpu_features = GPU_FEATURES_RAY_TRAVERSAL | GPU_FEATURES_NX,
		.gpu_id = 0x0f08ADBEfDEADBEE,
		.gpu_id_expected = 0x0f08AD00fDEADBEE,
		.product_major_expected = 0,
	},
	{
		.name = "has_rtu, has_nx, 9 cores, product major version 1",
		.shader_core_count = 9,
		.gpu_features = GPU_FEATURES_RAY_TRAVERSAL | GPU_FEATURES_NX,
		.gpu_id = 0x0f08ADBEfDEADBEE,
		.gpu_id_expected = 0x0f08AD01fDEADBEE,
		.product_major_expected = 1,
	},
	{
		.name = "has_rtu, has_nx, 1 core, product major version 3",
		.shader_core_count = 1,
		.gpu_features = GPU_FEATURES_RAY_TRAVERSAL | GPU_FEATURES_NX,
		.gpu_id = 0x0f08ADBEfDEADBEE,
		.gpu_id_expected = 0x0f08AD03fDEADBEE,
		.product_major_expected = 3,
	},
	{
		.name = "!has_rtu, has_nx, 10 cores, product major version 1",
		.shader_core_count = 10,
		.gpu_features = GPU_FEATURES_NX,
		.gpu_id = 0x0f08ADBEfDEADBEE,
		.gpu_id_expected = 0x0f08AD01fDEADBEE,
		.product_major_expected = 1,
	},
	{
		.name = "has_rtu, !has_nx, 10 cores, product major version 1",
		.shader_core_count = 10,
		.gpu_features = GPU_FEATURES_RAY_TRAVERSAL,
		.gpu_id = 0x0f08ADBEfDEADBEE,
		.gpu_id_expected = 0x0f08AD01fDEADBEE,
		.product_major_expected = 1,
	},
	{
		.name = "!has_rtu, !has_nx, 6 cores, product major version 1",
		.shader_core_count = 6,
		.gpu_features = 0,
		.gpu_id = 0x0f08ADBEfDEADBEE,
		.gpu_id_expected = 0x0f08AD01fDEADBEE,
		.product_major_expected = 1,
	},
	{
		.name = "!has_rtu, !has_nx, 1 core, product major version 3",
		.shader_core_count = 1,
		.gpu_features = 0,
		.gpu_id = 0x0f08ADBEfDEADBEE,
		.gpu_id_expected = 0x0f08AD03fDEADBEE,
		.product_major_expected = 3,
	},
};
KUNIT_ARRAY_PARAM_DESC(test_patch_gpu_id, patch_gpu_id_test_cases, name);

static void panthor_props_test_patch_gpu_id(struct kunit *test)
{
	struct patch_gpu_id_test_case *test_param =
		(typeof(test_param))(test->param_value);
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct drm_panthor_gpu_info *info = &ptdev->gpu_info;
	struct panthor_gpu_id *gpu_id = &ptdev->gpu_id;
	u64 gpu_id64;
	int ret;

	/* set up register values and props for the test */
	panthor_kunit_helper_gpu_id_set(test, test_param->gpu_id);

	ret = panthor_hw_init(ptdev);
	KUNIT_EXPECT_EQ(test, ret, 0);

	ptdev->props->shader_core_count = test_param->shader_core_count;
	info->gpu_features = test_param->gpu_features;

	panthor_props_arch_15_x_patch_gpu_id(ptdev);

	gpu_id64 = ((u64)info->gpu_id_hi << 32) | info->gpu_id;
	KUNIT_EXPECT_EQ(test, gpu_id64, test_param->gpu_id_expected);
	KUNIT_EXPECT_EQ(test, gpu_id->product_major, test_param->product_major_expected);
}

static struct kunit_case props_tests[] = {
	KUNIT_CASE_PARAM(panthor_props_test_patch_gpu_id, test_patch_gpu_id_gen_params),
	{ /* SENTINEL */ },
};

static struct kunit_suite props_test_suite = {
	.name = "panthor_props_test",
	.test_cases = props_tests,
	.init = props_test_init,
};

kunit_test_suite(props_test_suite);
