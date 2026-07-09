// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2024 Arm ltd. */

#include <kunit/test.h>
#include <linux/bitmap.h>

#include "panthor_kunit_helpers.h"

#define PERF_TEST_NR_CSG 1
#define PERF_TEST_NR_CS 1

static void panthor_perf_check_block_size(struct kunit *test)
{
	const size_t counters = 64;

	KUNIT_EXPECT_EQ(test, get_annotated_block_size(counters),
			sizeof(struct drm_panthor_perf_block_header) + counters * sizeof(u64));

}

static int panthor_perf_test_init(struct kunit *test)
{
	int ret;

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	ret = panthor_mock_fw_am_init(test, PERF_TEST_NR_CSG, PERF_TEST_NR_CS);
#else
	ret = panthor_mock_fw_csf_init(test, PERF_TEST_NR_CSG, PERF_TEST_NR_CS);
#endif
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

struct convert_test_case {
	const char *name;
	const u64 main_mask;
	const u64 subset_mask;
	const u64 result_mask;
};

const struct convert_test_case cases[] = {
	{
		.name = "Non-sparse main mask",
		.main_mask = 0b111,
		.subset_mask = 0b001,
		.result_mask = 0b001,
	},
	{
		.name = "Sparse main mask",
		.main_mask = 0b1101,
		.subset_mask = 0b1001,
		.result_mask = 0b0101,
	},
	{
		.name = "Full 64-bit main mask",
		.main_mask = 0b1010101010101010101010101010101010101010101010101010101010101010,
		.subset_mask = 0b1000100010001000100010001000100010001000100010001000100010001000,
		.result_mask = 0b0000000000000000000000000000000010101010101010101010101010101010,
	},
};

KUNIT_ARRAY_PARAM_DESC(convert, cases, name);

static void panthor_perf_check_phys_to_virt_mask(struct kunit *test)
{
	struct convert_test_case *test_param = (struct convert_test_case *)(test->param_value);

	KUNIT_EXPECT_EQ_MSG(test,
			    phys_mask_to_virt_mask(test_param->main_mask,
						   test_param->subset_mask),
			    test_param->result_mask, test_param->name);
}

struct expand_enable_test_case {
	const char *name;
	const u32 em;
	const u32 counters;
	DECLARE_BITMAP(expanded, PANTHOR_PERF_EM_BITS);
};

const struct expand_enable_test_case expand_em_cases[] = {
	{
		.name = "64 counter full mask handling",
		.em = U32_MAX,
		.counters = 64,
		.expanded = { U64_MAX, 0 },
	},
	{
		.name = "128 counter full mask handling",
		.em = U32_MAX,
		.counters = 128,
		.expanded = { U64_MAX, U64_MAX },
	},
};

KUNIT_ARRAY_PARAM_DESC(expand_em, expand_em_cases, name);

static void panthor_perf_check_hw_to_sw_em(struct kunit *test)
{
	struct expand_enable_test_case *test_param = (typeof(test_param))(test->param_value);
	DECLARE_BITMAP(output, PANTHOR_PERF_EM_BITS) = { 0 };
	int nbits = PANTHOR_PERF_EM_BITS;

	expand_enable_mask(test_param->em, test_param->counters, output);

	KUNIT_ASSERT_TRUE_MSG(test, bitmap_equal(output, test_param->expanded,
						 PANTHOR_PERF_EM_BITS),
			      "expected \"%*pb\", got \"%*pb\"\n",
			      nbits, test_param->expanded, nbits, output);
}

struct compress_enable_test_case {
	const char *name;
	DECLARE_BITMAP(mask, PANTHOR_PERF_EM_BITS);
	const u32 counters;
	const u32 expected_em;
};

const struct compress_enable_test_case compress_em_cases[] = {
	{
		.name = "64 bit counter full mask",
		.mask = { U64_MAX, 0 },
		.counters = 64,
		.expected_em = U32_MAX,
	},
	{
		.name = "64 bit counter partial mask",
		.mask = { 0b1111ul, 0 },
		.counters = 64,
		.expected_em = 0b11,
	},
	{
		.name = "128 bit counter partial mask",
		.mask = { 0b1111ul, 0 },
		.counters = 128,
		.expected_em = 0b1,
	},
	{
		.name = "128 bit counter full mask",
		.mask = { U64_MAX, U64_MAX },
		.counters = 128,
		.expected_em = U32_MAX,
	},
};

KUNIT_ARRAY_PARAM_DESC(compress_em, compress_em_cases, name);

static void panthor_perf_check_sw_to_hw_em(struct kunit *test)
{
	struct compress_enable_test_case *test_param = (typeof(test_param))(test->param_value);

	KUNIT_ASSERT_EQ(test, compress_enable_mask(test_param->counters, test_param->mask),
			test_param->expected_em);
}

struct perf_info_test_case {
	char *name;
	/** @features: Required for GPU emulation. */
	u64 gpu_id;
	u32 glb_perfcnt_features;
	u64 l2_features;
	u64 mem_features;
	u32 perfcnt_size;
	u64 num_counters;
	u64 shader_present;
	u64 neural_present;
	struct drm_panthor_perf_info expected_perf_info;
};

#define SMPL_HDR_SIZE (sizeof(struct drm_panthor_perf_sample_header))
#define BLK_HDR_SIZE (sizeof(struct drm_panthor_perf_block_header))
#define PRFCNT_FEATURES_SET_BLOCK_SIZE(x) (((x) >> 8) & GENMASK(7, 0))
#define MEM_FEATURES_SET_L2_SLICES(x) ((((x) - 1) << 8) & GENMASK(11, 8))
#define GLB_PERFCNT_SET_SIZES(hw_size, fw_size) ((((fw_size) >> 8) << 16) | (((hw_size) >> 8)))

struct perf_info_test_case perf_info_tests[] = {
	{
		.name = "Gx10 GPU with old FW",
		.gpu_id = 0xaDEADBEE,
		.glb_perfcnt_features = PRFCNT_FEATURES_SET_BLOCK_SIZE(256),
		.mem_features = MEM_FEATURES_SET_L2_SLICES(1),
		.perfcnt_size = GLB_PERFCNT_SET_SIZES(256, 0),
		.num_counters = 64,
		.shader_present = 0b101,
		.neural_present = 0,
		.expected_perf_info = (struct drm_panthor_perf_info) {
			.counters_per_block = 64,
			.sample_header_size = SMPL_HDR_SIZE,
			.block_header_size = BLK_HDR_SIZE,
			.sample_size = 2744,
			.cshw_blocks = 1,
			.tiler_blocks = 1,
			.memsys_blocks = 1,
			.shader_blocks  = 2,
		},
	},
};

KUNIT_ARRAY_PARAM_DESC(perf_info, perf_info_tests, name);

static void panthor_perf_check_info(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	struct perf_info_test_case *test_param = (typeof(test_param))(test->param_value);

	SET_CONST_U32(&glb_iface->control->perfcnt_features, test_param->glb_perfcnt_features);
	SET_CONST_U32(&glb_iface->control->perfcnt_size, test_param->perfcnt_size);

	/* set up register values and props for the test */
	panthor_kunit_helper_gpu_id_set(test, test_param->gpu_id);

	KUNIT_ASSERT_EQ(test, panthor_hw_init(ptdev), 0);
	KUNIT_ASSERT_EQ(test, panthor_mock_props_init(test), 0);

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER)) {
		u32 l2_features_hi = upper_32_bits(test_param->l2_features);
		u32 l2_features_lo = lower_32_bits(test_param->l2_features);

		SET_CONST_U32(&ptdev->gpu_info.l2_features_hi, l2_features_hi);
		SET_CONST_U32(&ptdev->gpu_info.l2_features, l2_features_lo);
	} else {
		SET_CONST_U64(&ptdev->gpu_info.mem_features, test_param->mem_features);
	}

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PRFCNT_FEATURES)) {
		u64 block_size = test_param->num_counters; // TODO This needs some conversion

		if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER))
			panthor_kunit_helper_reg_set64(test, DISCOVER_PRFCNT_FEATURES, block_size);
		else
			panthor_kunit_helper_reg_set64(test, GPU_PRFCNT_FEATURES, block_size);
	}

	SET_CONST_U64(&ptdev->gpu_info.shader_present, test_param->shader_present);
	SET_CONST_U64(&ptdev->gpu_info.neural_present, test_param->neural_present);

	panthor_perf_info_init(ptdev);

	struct drm_panthor_perf_info *const perf_info = &ptdev->perf_info;
	struct drm_panthor_perf_info *const ref_perf_info = &test_param->expected_perf_info;

	KUNIT_ASSERT_EQ(test, perf_info->counters_per_block, ref_perf_info->counters_per_block);
	KUNIT_ASSERT_EQ(test, perf_info->sample_header_size, ref_perf_info->sample_header_size);
	KUNIT_ASSERT_EQ(test, perf_info->block_header_size, ref_perf_info->block_header_size);
	KUNIT_ASSERT_EQ(test, perf_info->sample_size, ref_perf_info->sample_size);
	KUNIT_ASSERT_EQ(test, perf_info->fw_blocks, ref_perf_info->fw_blocks);
	KUNIT_ASSERT_EQ(test, perf_info->cshw_blocks, ref_perf_info->cshw_blocks);
	KUNIT_ASSERT_EQ(test, perf_info->memsys_blocks, ref_perf_info->memsys_blocks);
	KUNIT_ASSERT_EQ(test, perf_info->shader_blocks, ref_perf_info->shader_blocks);
	KUNIT_ASSERT_EQ(test, perf_info->neural_blocks, ref_perf_info->neural_blocks);
}

struct cycle_count_test_case {
	const char *name;
	ktime_t time;
	u64 expected_cycles;
	struct perf_clk_data data;
};

struct cycle_count_test_case cycle_count_tests[] = {
	{
		.name = "Timestamp older than last tracked freq",
		.time = 50 * NSEC_PER_SEC,
		.expected_cycles = 250,
		.data = {
			.diff_start = 0,
			.diff_end = 1,
			.clk_diffs = {
				{
					.prev_freq = 15,
					.curr_freq = 10,
					.ts = 100 * NSEC_PER_SEC,
					.cycles_elapsed = 1000,
				}
			},
		},
	},
	{
		.name = "Timestamp within tracked freqs",
		.time = 50 * NSEC_PER_SEC,
		.expected_cycles = 500,
		.data = {
			.diff_start = 0,
			.diff_end = 1,
			.clk_diffs = {
				{
					.prev_freq = 15,
					.curr_freq = 10,
					.ts = 10  * NSEC_PER_SEC,
					.cycles_elapsed = 100,
				},
				{
					.prev_freq = 10,
					.curr_freq = 20,
					.ts = 70  * NSEC_PER_SEC,
					.cycles_elapsed = 700,
				}
			},
		},
	},
	{
		.name = "Timestamp after tracked freqs",
		.time = 100 * NSEC_PER_SEC,
		.expected_cycles = 1300,
		.data = {
			.diff_start = 0,
			.diff_end = 1,
			.clk_diffs = {
				{
					.prev_freq = 15,
					.curr_freq = 10,
					.ts = 10  * NSEC_PER_SEC,
					.cycles_elapsed = 100,
				},
				{
					.prev_freq = 10,
					.curr_freq = 20,
					.ts = 70  * NSEC_PER_SEC,
					.cycles_elapsed = 700,
				}
			},
		},
	},
};
KUNIT_ARRAY_PARAM_DESC(cycle_count, cycle_count_tests, name);

static void panthor_perf_check_clk_est(struct kunit *test)
{
	struct cycle_count_test_case *test_param = (typeof(test_param))(test->param_value);

	spin_lock_init(&test_param->data.lock);

	KUNIT_ASSERT_EQ(test, panthor_perf_clk_get_cycles(&test_param->data, test_param->time),
			test_param->expected_cycles);
}

static void panthor_perf_check_clk_hist_overwrite(struct kunit *test)
{
	struct perf_clk_data clkd = { };

	for (size_t i = 0; i < MAX_CLK_DIFFS; i++)
		panthor_perf_clk_add_diff(&clkd, i * ns_to_ktime(NSEC_PER_SEC),
					  10 * i, 10 * (i + 1));

	panthor_perf_clk_add_diff(&clkd, MAX_CLK_DIFFS * ns_to_ktime(NSEC_PER_SEC),
				  MAX_CLK_DIFFS * 10, (MAX_CLK_DIFFS + 1) * 10);

	KUNIT_ASSERT_NE(test, clkd.diff_start, 0);
	KUNIT_ASSERT_EQ(test, clkd.diff_end, 1);
}

static struct kunit_case perf_tests[] = {
	KUNIT_CASE(panthor_perf_check_block_size),
	KUNIT_CASE_PARAM(panthor_perf_check_phys_to_virt_mask, convert_gen_params),
	KUNIT_CASE_PARAM(panthor_perf_check_hw_to_sw_em, expand_em_gen_params),
	KUNIT_CASE_PARAM(panthor_perf_check_sw_to_hw_em, compress_em_gen_params),
	KUNIT_CASE_PARAM(panthor_perf_check_info, perf_info_gen_params),
	KUNIT_CASE_PARAM(panthor_perf_check_clk_est, cycle_count_gen_params),
	KUNIT_CASE(panthor_perf_check_clk_hist_overwrite),
	{}
};

static struct kunit_suite perf_test_suite = {
	.name = "panthor_perf_test",
	.test_cases = perf_tests,
	.init = panthor_perf_test_init,
};

kunit_test_suite(perf_test_suite);
