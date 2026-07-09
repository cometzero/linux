// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include "panthor_governor_test.h"
#include "panthor_governor_test_helpers.h"
#include "panthor_governor_test_device.h"

#include "../panthor_governor_core_mask.h"
#include "../panthor_governor_device.h"
#include "../panthor_governor_hw_access.h"
#include "../panthor_governor_ipa.h"

#include <linux/clk-provider.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/kprobes.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

KUNIT_DEFINE_ACTION_WRAPPER(panthor_governor_dt_term_wrapper,
			    panthor_governor_dt_term,
			    struct panthor_governor_fixture *);

#define CLOCK_FREQ_HIGHEST_OPP 100000000 /* 100 MHz*/
#define REGULATOR_VOLTAGE_HIGHEST_OPP 820000 /* 820 uV*/

static u32 clock_freq_10mhz = cpu_to_be32(10000000);
static u32 clock_cells[] = { 0x0 };

static u32 regulator_650uv = cpu_to_be32(650000);
static u32 regulator_700uv = cpu_to_be32(700000);
static u32 regulator_820uv = cpu_to_be32(REGULATOR_VOLTAGE_HIGHEST_OPP);

static u64 freq_10mhz = cpu_to_be64(10000000);
static u64 freq_50mhz = cpu_to_be64(50000000);
static u64 freq_100mhz = cpu_to_be64(CLOCK_FREQ_HIGHEST_OPP);

static phandle clock_flex_phandle[] = { U32_MAX - OF_DEVICE_FLEX_CLOCK };
static phandle gpu_reg_flex_phandle[] = { U32_MAX - OF_DEVICE_FLEX_REGULATOR };

/* clang-format off */
static struct panthor_governor_fixture_of of_clock_flex_dev = {
	.node = NULL,
	.node_name = TEST_CLOCK_FLEX_NAME,
	.compatibles = {TEST_CLOCK_FLEX_COMPATIBLE},
	.num_compatibles = 1,
	.properties = {
		{
			.name = "clock-output-names",
			.value = "flex",
			.length = sizeof("flex"),
		},
		{
			.name = "clock-frequency",
			.value = &clock_freq_10mhz,
			.length = sizeof(clock_freq_10mhz),
		},
		{
			.name = "phandle",
			.value = clock_flex_phandle,
			.length = sizeof(clock_flex_phandle),
		},
		{
			.name = "#clock-cells",
			.value = clock_cells,
			.length = sizeof(clock_cells),
		},
	},
};

static struct panthor_governor_fixture_of of_regulator_flex_dev = {
	.node = NULL,
	.node_name = TEST_REGULATOR_FLEX_NAME,
	.compatibles = { TEST_REGULATOR_FLEX_COMPATIBLE },
	.num_compatibles = 1,
	.properties = {
		{
			.name = "regulator-name",
			.value = CLOCK_NAME,
			.length = sizeof(CLOCK_NAME),
		},
		{
			.name = "regulator-min-microvolt",
			.value = &regulator_650uv,
			.length = sizeof(regulator_650uv),
		},
		{
			.name = "regulator-max-microvolt",
			.value = &regulator_820uv,
			.length = sizeof(regulator_820uv),
		},
		{
			.name = "phandle",
			.value = gpu_reg_flex_phandle,
			.length = sizeof(gpu_reg_flex_phandle),
		},
	}
};

static struct panthor_governor_fixture_of opp_10mhz_650uv = {
	.node = NULL,
	.node_name = "OF_OPP_10MHZ_650UV",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &freq_10mhz,
			.length = sizeof(freq_10mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_650uv,
			.length = sizeof(regulator_650uv),
		},
	},
};

static struct panthor_governor_fixture_of opp_50mhz_700uv = {
	.node = NULL,
	.node_name = "OF_OPP_10MHZ_700UV",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &freq_50mhz,
			.length = sizeof(freq_50mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_700uv,
			.length = sizeof(regulator_700uv),
		},
	},
};

static struct panthor_governor_fixture_of opp_100mhz_820uv = {
	.node = NULL,
	.node_name = "OF_OPP_10MHZ_820UV",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &freq_100mhz,
			.length = sizeof(freq_100mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_820uv,
			.length = sizeof(regulator_820uv),
		},
	},
};

static struct panthor_governor_fixture_of *opps_variable_freq_voltage[] = {
	&opp_10mhz_650uv,
	&opp_50mhz_700uv,
	&opp_100mhz_820uv,
};

/* clang-format on */

struct property gpu_clk_flex_prop = {
	.name = "clocks",
	.value = clock_flex_phandle,
	.length = sizeof(clock_flex_phandle),
};

struct property gpu_regulator_flex_prop = {
	.name = "regulator-flex-supply",
	.value = gpu_reg_flex_phandle,
	.length = sizeof(gpu_reg_flex_phandle),
};

struct property *gpu_node_props_flex[] = { &gpu_clk_flex_prop, &gpu_regulator_flex_prop };

static int disable_gpu_features_ioremap_init(struct platform_device *pdev)
{
	struct panthor_governor_fixture_data *active_data =
		panthor_governor_get_active_fixture_data();

	int ret = helper_ioremap_init(pdev);

	gpu_writeq(0x0, active_data->reg + GOV_FEATURES);

	return ret;
}

static int gpu_access_trap(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct panthor_governor_device *mdev;
	unsigned long addr = regs_get_kernel_argument(regs, 0);

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	mdev = platform_get_drvdata(data->pdev_gpu);

	dev_dbg(mdev->dev, "%s: accessing 0x%lX", __func__, addr);

	if (addr >= ((unsigned long)data->reg + PANTHOR_GOVERNOR_REG_SIZE) ||
	    addr < (unsigned long)data->reg) {

		dev_dbg(mdev->dev, "%s: It is not a GPU access", __func__);
		return 0;
	}

	KUNIT_EXPECT_TRUE(data->test, __clk_is_enabled(mdev->clk));

	return 0;
}

void test_panthor_governor_device_init_term(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev = fixture->data->pdev_gpu;
	struct panthor_governor_device *mdev;
	const int ref_pdev_count = panthor_governor_get_pdev_count();
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct devfreq_dev_profile devfreq_profile = { 0 };
	struct panthor_governor_device_cfg cfg = { NULL };
	struct kretprobe gpu_read_kprobe = {
		.kp.symbol_name = "readl",
		.entry_handler = gpu_access_trap,
	};
	struct kretprobe gpu_write_kprobe = {
		.kp.symbol_name = "writel",
		.entry_handler = gpu_access_trap,
	};

	KUNIT_ASSERT_TRUE(test, register_kretprobe(&gpu_read_kprobe) == 0);
	KUNIT_ASSERT_TRUE(test, register_kretprobe(&gpu_write_kprobe) == 0);

	/* Invalid pdev pointer */
	KUNIT_EXPECT_FALSE(test, panthor_governor_device_init(NULL, &cfg) == 0);

	panthor_governor_device_term(NULL);

	/* Invalid cfg pointer */
	KUNIT_EXPECT_FALSE(test, panthor_governor_device_init(pdev, NULL) == 0);

	/* No client cfg supplied */
	KUNIT_EXPECT_FALSE(test, panthor_governor_device_init(pdev, &cfg) == 0);

	KUNIT_EXPECT_EQ(test, panthor_governor_get_pdev_count(), ref_pdev_count);

	/* Custom IO init/term, enabled Core Mask and IPA, default devfreq profile */
	cfg.funcs.governor = &governor_funcs;

	KUNIT_EXPECT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);

	KUNIT_EXPECT_GT(test, panthor_governor_get_pdev_count(), ref_pdev_count);

	mdev = platform_get_drvdata(pdev);
	KUNIT_EXPECT_NOT_NULL(test, mdev->core_mask);
	if (mdev->core_mask)
		KUNIT_EXPECT_NOT_NULL(test, mdev->core_mask->dev);
	KUNIT_EXPECT_NOT_NULL(test, mdev->ipa);
	if (mdev->ipa)
		KUNIT_EXPECT_NOT_NULL(test, mdev->ipa[0]->dev);
	KUNIT_EXPECT_NE(test, mdev->devfreq_profile.polling_ms, 0);

	panthor_governor_device_term(pdev);

	KUNIT_EXPECT_EQ(test, panthor_governor_get_pdev_count(), ref_pdev_count);

	/* Disabled Core Mask and IPA, custom Devfreq profile */
	devfreq_profile.polling_ms = PANTHOR_GOVERNOR_POLLING_MS_MAX;
	cfg.devfreq_profile = &devfreq_profile;
	governor_funcs.ioremap_init = &disable_gpu_features_ioremap_init;

	KUNIT_EXPECT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);

	KUNIT_EXPECT_GT(test, panthor_governor_get_pdev_count(), ref_pdev_count);

	mdev = platform_get_drvdata(pdev);
	KUNIT_EXPECT_NOT_NULL(test, mdev->core_mask);
	if (mdev->core_mask)
		KUNIT_EXPECT_NOT_NULL(test, mdev->core_mask->dev);
	KUNIT_EXPECT_FALSE(test, mdev->core_mask->active);
	KUNIT_EXPECT_NOT_NULL(test, mdev->ipa);
	if (mdev->ipa)
		KUNIT_EXPECT_NOT_NULL(test, mdev->ipa[0]->dev);
	KUNIT_EXPECT_FALSE(test, mdev->ipa[0]->active);
	KUNIT_EXPECT_EQ(test, mdev->devfreq_profile.polling_ms, PANTHOR_GOVERNOR_POLLING_MS_MAX);

	panthor_governor_device_term(pdev);

	KUNIT_EXPECT_EQ(test, panthor_governor_get_pdev_count(), ref_pdev_count);

	unregister_kretprobe(&gpu_read_kprobe);
	unregister_kretprobe(&gpu_write_kprobe);
}

static u64 helper_core_mask_get(struct panthor_governor_core_mask_client *client)
{
	struct panthor_governor_fixture_data *active_data =
		panthor_governor_get_active_fixture_data();

	return gpu_readq(active_data->reg + GOV_CORE_MASK);
}

static int helper_core_mask_update(struct panthor_governor_core_mask_client *client,
				   u64 target_core_mask)
{
	struct panthor_governor_fixture_data *active_data =
		panthor_governor_get_active_fixture_data();

	gpu_writeq(target_core_mask, active_data->reg + GOV_CORE_MASK);

	return 0;
}

static void test_device_register_unregister(struct kunit *test,
				struct panthor_governor_core_mask_client_funcs *core_mask_funcs)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev = fixture->data->pdev_gpu;
	const int ref_pdev_count = panthor_governor_get_pdev_count();
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_ipa_client_funcs ipa_client_funcs = { NULL };
	struct panthor_governor_device_cfg cfg = { .devfreq_profile = NULL,
						    .funcs = {
							    .core_mask = core_mask_funcs,
							    .ipa = &ipa_client_funcs,
							    .governor = &governor_funcs,
						    } };
	struct kretprobe gpu_read_kprobe = {
		.kp.symbol_name = "readl",
		.entry_handler = gpu_access_trap,
	};
	struct kretprobe gpu_write_kprobe = {
		.kp.symbol_name = "writel",
		.entry_handler = gpu_access_trap,
	};

	KUNIT_ASSERT_TRUE(test, register_kretprobe(&gpu_read_kprobe) == 0);
	KUNIT_ASSERT_TRUE(test, register_kretprobe(&gpu_write_kprobe) == 0);

	KUNIT_EXPECT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);

	KUNIT_EXPECT_GT(test, panthor_governor_get_pdev_count(), ref_pdev_count);

	/* Invalid pdev */
	KUNIT_EXPECT_FALSE(test, panthor_governor_device_register(NULL) == 0);
	panthor_governor_device_unregister(NULL);

	/* Valid pdev */
	KUNIT_EXPECT_TRUE(test, panthor_governor_device_register(pdev) == 0);

	KUNIT_EXPECT_EQ(test, helper_core_mask_get(NULL), CORE_MASK_LOWEST_OPP);

	/* Governor should be able to unregister regardless of RPM status. */
	pm_runtime_get_sync(&pdev->dev);
	panthor_governor_device_unregister(pdev);
	pm_runtime_put(&pdev->dev);

	panthor_governor_device_term(pdev);

	KUNIT_EXPECT_EQ(test, panthor_governor_get_pdev_count(), ref_pdev_count);

	unregister_kretprobe(&gpu_read_kprobe);
	unregister_kretprobe(&gpu_write_kprobe);
}

void test_panthor_governor_device_register_unregister(struct kunit *test)
{
	test_device_register_unregister(test, NULL);
}

void test_panthor_governor_device_register_unregister_ext_core_mask_func(struct kunit *test)
{
	struct panthor_governor_core_mask_client_funcs core_mask_funcs = {
		.update = &helper_core_mask_update,
		.get = &helper_core_mask_get,
	};

	test_device_register_unregister(test, &core_mask_funcs);
}
static int helper_ipa_get_status_mock_utilization(struct panthor_governor_ipa_client *client,
						  struct devfreq_dev_status *status)
{
	struct clk *clk = clk_get(client->dev, NULL);

	status->total_time = 0xDEADBEEF;
	status->busy_time = 0xDEADBEEF;
	status->current_frequency = clk_get_rate(clk);
	clk_put(clk);

	return 0;
}

/* This test validates the correct handling of cached mdev->current_frequency. It is especially
 * important when real clock frequency differs from the targeted one. A fixed clock is used
 * to enforce such 'clock frequency - cached current_frequency' misalignment.
 */
void test_panthor_governor_device_current_frequency(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev = fixture->data->pdev_gpu;
	struct panthor_governor_device *mdev;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_device_cfg cfg = { .devfreq_profile = NULL,
						    .funcs = {
							    .core_mask = NULL,
							    .ipa = NULL,
							    .governor = &governor_funcs,
						    } };
	struct devfreq_dev_status status;
	unsigned long target_frequency = CLOCK_FREQ_HIGHEST_OPP;
	int err;

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);

	mdev = dev_get_drvdata(&pdev->dev);

	pm_runtime_get_sync(mdev->dev);
	if (mdev->devfreq)
		devfreq_suspend_device(mdev->devfreq);

	err = panthor_governor_test_device_target(mdev->dev, &target_frequency);
	KUNIT_EXPECT_TRUE(test, err == 0);
	KUNIT_EXPECT_EQ(test, target_frequency, CLOCK_FREQ_HIGHEST_OPP);
	KUNIT_EXPECT_EQ(test, mdev->current_frequency, CLOCK_FREQ_HIGHEST_OPP);

	err = panthor_governor_test_device_status(mdev->dev, &status);
	KUNIT_EXPECT_TRUE(test, err == 0);
	KUNIT_EXPECT_EQ(test, status.current_frequency, mdev->current_frequency);

	if (mdev->devfreq)
		devfreq_resume_device(mdev->devfreq);
	pm_runtime_put(mdev->dev);

	panthor_governor_device_unregister(pdev);
	panthor_governor_device_term(pdev);
}

void test_panthor_governor_device_status_target_runtime_suspended(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev = fixture->data->pdev_gpu;
	struct panthor_governor_device *mdev;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_ipa_client_funcs ipa_client_funcs = {
				.get_status = &helper_ipa_get_status_mock_utilization,
	};
	struct panthor_governor_device_cfg cfg = { .devfreq_profile = NULL,
						    .funcs = {
							    .core_mask = NULL,
							    .ipa = &ipa_client_funcs,
							    .governor = &governor_funcs,
						    } };
	struct devfreq_dev_status status;
	unsigned long target_frequency = CLOCK_FREQ_HIGHEST_OPP;
	int err;

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);

	mdev = dev_get_drvdata(&pdev->dev);

	KUNIT_ASSERT_TRUE(test, pm_runtime_suspend(mdev->dev) >= 0);

	err = panthor_governor_test_device_status(mdev->dev, &status);
	KUNIT_EXPECT_TRUE(test, err == 0);
	KUNIT_EXPECT_EQ(test, status.total_time, 0);
	KUNIT_EXPECT_EQ(test, status.busy_time, 0);
	KUNIT_EXPECT_EQ(test, status.current_frequency, mdev->current_frequency);

	err = panthor_governor_test_device_target(mdev->dev, &target_frequency);
	KUNIT_EXPECT_TRUE(test, err == 0);
	KUNIT_EXPECT_NE(test, target_frequency, mdev->current_frequency);

	panthor_governor_device_unregister(pdev);
	panthor_governor_device_term(pdev);
}

void test_panthor_governor_device_target(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev;
	struct panthor_governor_device *mdev;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_device_cfg cfg = { .devfreq_profile = NULL,
						    .funcs = {
							    .core_mask = NULL,
							    .ipa = NULL,
							    .governor = &governor_funcs,
						    } };
	struct panthor_governor_devicetree overlay;
	unsigned long expected_freq = CLOCK_FREQ_HIGHEST_OPP;
	int err;

	panthor_governor_set_base_overlay(&overlay);
	overlay.root_devs.clk = &of_clock_flex_dev;
	overlay.root_devs.regulator = &of_regulator_flex_dev;
	overlay.root_devs.gpu_props = gpu_node_props_flex;
	overlay.root_devs.nr_props = ARRAY_SIZE(gpu_node_props_flex);
	overlay.dev_nodes.opps = opps_variable_freq_voltage;
	overlay.dev_nodes.nr_opps = ARRAY_SIZE(opps_variable_freq_voltage);

	KUNIT_ASSERT_TRUE(test, panthor_governor_dt_init(fixture, &overlay, of_root) == 0);
	kunit_add_action_assert(test, panthor_governor_dt_term, fixture);

	panthor_governor_regulator_flex_driver_register(test);
	panthor_governor_clock_flex_driver_register(test);
	panthor_governor_platform_driver_register(test);

	pdev = fixture->data->pdev_gpu;

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);

	mdev = dev_get_drvdata(&pdev->dev);

	pm_runtime_get_sync(mdev->dev);
	if (mdev->devfreq)
		devfreq_suspend_device(mdev->devfreq);

	err = panthor_governor_test_device_target(mdev->dev, &expected_freq);
	KUNIT_EXPECT_TRUE(test, err == 0);
	KUNIT_EXPECT_EQ(test, expected_freq, CLOCK_FREQ_HIGHEST_OPP);
	KUNIT_EXPECT_EQ(test, clk_get_rate(mdev->clk), CLOCK_FREQ_HIGHEST_OPP);
	KUNIT_EXPECT_EQ(test, regulator_get_voltage(mdev->regulator_data.regulator),
			REGULATOR_VOLTAGE_HIGHEST_OPP);

	if (mdev->devfreq)
		devfreq_resume_device(mdev->devfreq);
	pm_runtime_put(mdev->dev);

	panthor_governor_device_unregister(pdev);
	panthor_governor_device_term(pdev);
}
