// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include "panthor_governor_test_helpers.h"
#include "panthor_governor_test_ipa.h"

#include "../panthor_governor_core_mask.h"
#include "../panthor_governor_device.h"
#include "../panthor_governor_hw_access.h"
#include "../panthor_governor_ipa.h"
#include "../panthor_governor_ipa_control.h"

#include <linux/clk-provider.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/devfreq.h>
#include <linux/kprobes.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/version.h>

KUNIT_DEFINE_ACTION_WRAPPER(panthor_governor_device_term_wrapper,
			    panthor_governor_device_term,
			    struct platform_device *);
KUNIT_DEFINE_ACTION_WRAPPER(panthor_governor_device_unregister_wrapper,
			    panthor_governor_device_unregister,
			    struct platform_device *);

struct ipa_utilization {
	unsigned long active_time;
	unsigned long aw_switch_time;
	unsigned long clk_rate;
};

static void helper_setup_governor(struct kunit *test,
				  struct panthor_governor_device_cfg *cfg,
				  struct panthor_governor_device **mdev,
				  unsigned long *cur_freq)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev = fixture->data->pdev_gpu;

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, cfg) == 0);
	kunit_add_action_assert(test, panthor_governor_device_term, pdev);
	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);
	kunit_add_action_assert(test, panthor_governor_device_unregister, pdev);

	*mdev = platform_get_drvdata(pdev);

	*cur_freq = clk_get_rate((*mdev)->clk);
}

/**
 * test_panthor_governor_ipa_valid_poll_interval() - Test to validate the IPA polling
 *                                                    range.
 *
 * @test: Kunit test
 *
 * This test checks that the interface limits placed on the GPU Governor module
 * with respect to the devfreq polling interval are respected. We combine three
 * checks into this test:
 * 1. A polling interval of less than PANTHOR_GOVERNOR_POLLING_MS_MIN should
 *    cause the driver initialization to fail.
 * 2. A polling interval of more than PANTHOR_GOVERNOR_POLLING_MS_MAX should
 *    cause the driver initialization to fail.
 * 3. A polling interval greater than PANTHOR_GOVERNOR_POLLING_MS_MIN but smaller
 *    than PANTHOR_GOVERNOR_POLLING_MS_MAX should cause the driver initialization
 *    to succeed.
 */
void test_panthor_governor_ipa_valid_poll_interval(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev = fixture->data->pdev_gpu;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct devfreq_dev_profile df_profile = { 0 };
	struct panthor_governor_device_cfg cfg = { .devfreq_profile = &df_profile,
						    .funcs = {
							    .governor = &governor_funcs,
						    } };

	df_profile.polling_ms = PANTHOR_GOVERNOR_POLLING_MS_MIN - 1;
	KUNIT_EXPECT_FALSE(test, panthor_governor_device_init(pdev, &cfg) == 0);

	df_profile.polling_ms = PANTHOR_GOVERNOR_POLLING_MS_MAX + 1;
	KUNIT_EXPECT_FALSE(test, panthor_governor_device_init(pdev, &cfg) == 0);

	df_profile.polling_ms = PANTHOR_GOVERNOR_POLLING_MS_DEFAULT;
	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	kunit_add_action_assert(test, panthor_governor_device_term, pdev);

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);
	kunit_add_action_assert(test, panthor_governor_device_unregister, pdev);
}

/**
 * test_panthor_governor_ipa_control_setup() - Test the IPA control interface can be
 *                                              correctly initialized.
 *
 * @test: Kunit test
 *
 * This test verifies that the configuration of the IPA_CONTROL register
 * interface is done correctly for gathering utilization data. In particular,
 * we verify that:
 * 1) The TIMER register is not used. So it must be zero.
 * 2) The SELECT_CSHW has a single entry written to it, corresponding to GPU_ACTIVE.
 * 3) The correct SELECT_CSHW clump is written to.
 */
void test_panthor_governor_ipa_control_setup(struct kunit *test)
{
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct panthor_governor_device *mdev;
	struct panthor_governor_device_cfg cfg = { .funcs = {
							    .governor = &governor_funcs,
						    } };
	unsigned long cur_freq;
	u32 timer_val;
	u64 select_cshw;

	helper_setup_governor(test, &cfg, &mdev, &cur_freq);

	KUNIT_EXPECT_NE(test, cur_freq, 0);

	pm_runtime_get_sync(mdev->dev);

	timer_val = readl(data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_TIMER);
	KUNIT_EXPECT_EQ(test, timer_val, 0);

	select_cshw = gpu_readq(data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_SELECT_CSHW);
	KUNIT_EXPECT_EQ(test, select_cshw, GOV_IPA_CONTROL_GPU_ACTIVE_IDX);

	pm_runtime_put(mdev->dev);
}

static void helper_test_gpu_governor_ipa_utilization_kprobes(struct kunit *test,
							     struct kretprobe *kprobe)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct panthor_governor_fixture_data *data = fixture->data;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_device *mdev;
	struct panthor_governor_device_cfg cfg = { .devfreq_profile = NULL,
						    .funcs = {
							    .governor = &governor_funcs,
						    } };
	struct ipa_utilization *ipa_data = (struct ipa_utilization *)data->custom_data;
	int err;

	init_completion(&data->test_completion);

	helper_setup_governor(test, &cfg, &mdev, &ipa_data->clk_rate);

	err = register_kretprobe(kprobe);

	KUNIT_ASSERT_TRUE_MSG(
		test, err == 0, "Could not register IPA get status kprobe (err:%d)", err);

	pm_runtime_get(mdev->dev);

	KUNIT_EXPECT_NE_MSG(
		test,
		wait_for_completion_timeout(&data->test_completion, KPROBE_TIMEOUT_JIFFIES),
		0,
		"Timed out waiting for devfreq status kprobe!");

	pm_runtime_put(mdev->dev);

	unregister_kretprobe(kprobe);
}

static int helper_ipa_get_status_write_cycles(struct kretprobe_instance *ri, struct pt_regs *regs,
					      u64 gpu_active_ms, u64 aw_switch_ms)
{
	struct panthor_governor_ipa_client *client =
		(struct panthor_governor_ipa_client *)regs_get_kernel_argument(regs, 0);
	struct devfreq_dev_status *df_status =
		(struct devfreq_dev_status *)regs_get_kernel_argument(regs, 1);
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization *ipa_data;
	struct devfreq_dev_status **kprobe_addr = (struct devfreq_dev_status **)ri->data;
	u64 gpu_active_cycles;
	u64 aw_switch_cycles;

	if (IS_ERR_OR_NULL(df_status))
		return 0;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Calling status entry handler after test fixture is done!");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	if (client->reg != (data->reg + GOV_IPA_CONTROL)) {
		pr_info("Skipping AW switch full handler, different clients");

		return KPROBE_SKIP_EXIT_HANDLER;
	}

	ipa_data = (struct ipa_utilization *)data->custom_data;

	gpu_active_cycles = helper_ms_to_gpu_cycles(gpu_active_ms, ipa_data->clk_rate);
	aw_switch_cycles = helper_ms_to_gpu_cycles(aw_switch_ms, ipa_data->clk_rate);

	gpu_writeq(gpu_active_cycles, data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_VALUE_BASE);
	gpu_writeq(gpu_readq(data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_VALUE_AW_SWITCH) +
		   aw_switch_cycles, data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_VALUE_AW_SWITCH);

	*kprobe_addr = df_status;

	return 0;
}

static int ipa_get_status_entry_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	return helper_ipa_get_status_write_cycles(ri, regs, PANTHOR_GOVERNOR_POLLING_MS_DEFAULT,
						  0);
}

static int ipa_get_status_exit_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct devfreq_dev_status *df_status = *(struct devfreq_dev_status **)ri->data;
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	const unsigned long expected_busy_time = PANTHOR_GOVERNOR_POLLING_MS_DEFAULT *
						 NSEC_PER_MSEC;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	if (IS_ERR_OR_NULL(df_status)) {
		pr_err("Did not save pointer to devfreq device status");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	/* Note: we do not check total time, because that's up to the scheduling delay on the
	 * devfreq deferred work item, and the timing is not stable.
	 * busy and switching time are exclusive. busy_time shouldn't be affected by switching time.
	 */
	KUNIT_EXPECT_EQ(data->test, df_status->busy_time, expected_busy_time);

	complete(&data->test_completion);

	return 0;
}

static int ipa_get_status_aw_switch_exit_handler(struct kretprobe_instance *ri,
						 struct pt_regs *regs)
{
	struct devfreq_dev_status *df_status = *(struct devfreq_dev_status **)ri->data;
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization *ipa_data;
	unsigned long expected_busy_time;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	if (IS_ERR_OR_NULL(df_status)) {
		pr_err("Did not save pointer to devfreq device status");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	ipa_data = (struct ipa_utilization *)data->custom_data;
	expected_busy_time = (ipa_data->active_time + ipa_data->aw_switch_time) * NSEC_PER_MSEC;

	/* Note: we do not check total time, because that's up to the scheduling delay on the
	 * devfreq deferred work item, and the timing is not stable.
	 * Switching time must be considered as GPU activeness.
	 */
	pr_debug("Expecting df_status->busy_time(%lu) == active_time(%lu) + aw_switch_time(%lu)\n",
		df_status->busy_time,
		ipa_data->active_time * NSEC_PER_MSEC,
		ipa_data->aw_switch_time * NSEC_PER_MSEC);
	KUNIT_EXPECT_EQ(data->test, df_status->busy_time, expected_busy_time);

	complete(&data->test_completion);

	return 0;
}

static int ipa_get_status_aw_switch_partial_entry_handler(struct kretprobe_instance *ri,
							  struct pt_regs *regs)
{
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization *ipa_data;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	ipa_data = (struct ipa_utilization *)data->custom_data;

	return helper_ipa_get_status_write_cycles(ri, regs, ipa_data->active_time,
						  ipa_data->aw_switch_time);
}

static int helper_ipa_get_status_write_status(struct kretprobe_instance *ri, struct pt_regs *regs,
					      u32 status)
{
	struct panthor_governor_ipa_client *client =
		(struct panthor_governor_ipa_client *)regs_get_kernel_argument(regs, 0);
	struct devfreq_dev_status *df_status =
		(struct devfreq_dev_status *)regs_get_kernel_argument(regs, 1);
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct devfreq_dev_status **kprobe_addr = (struct devfreq_dev_status **)ri->data;
	u32 ipa_control_status;

	if (IS_ERR_OR_NULL(df_status))
		return 0;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Calling status entry handler after test fixture is done!");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	if (client->reg != (data->reg + GOV_IPA_CONTROL)) {
		pr_info("Skipping AW switch full handler, different clients");

		return KPROBE_SKIP_EXIT_HANDLER;
	}

	ipa_control_status = readl(data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_STATUS);
	writel(ipa_control_status | status, data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_STATUS);

	*kprobe_addr = df_status;

	return 0;
}

static int helper_ipa_get_status_write_select_cshw(struct kretprobe_instance *ri,
						   struct pt_regs *regs, u64 value)
{
	struct panthor_governor_ipa_client *client =
		(struct panthor_governor_ipa_client *)regs_get_kernel_argument(regs, 0);
	struct devfreq_dev_status *df_status =
		(struct devfreq_dev_status *)regs_get_kernel_argument(regs, 1);
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct devfreq_dev_status **kprobe_addr = (struct devfreq_dev_status **)ri->data;

	if (IS_ERR_OR_NULL(df_status))
		return 0;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("data is ERR_OR_NULL!");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	if (client->reg != (data->reg + GOV_IPA_CONTROL)) {
		pr_info("Client reg is different from IPA_CONTROL register page");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	gpu_writeq(value, data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_SELECT_CSHW);

	*kprobe_addr = df_status;

	return 0;
}

static int ipa_get_status_prot_entry_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization *ipa_data;
	int ret;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	ipa_data = (struct ipa_utilization *)data->custom_data;
	ret = helper_ipa_get_status_write_cycles(ri, regs, ipa_data->active_time,
						     ipa_data->aw_switch_time);

	if (!ret)
		ret = helper_ipa_get_status_write_status(ri, regs, STATUS_PROTECTED_MODE);

	return ret;
}

static int ipa_get_status_prot_exit_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct devfreq_dev_status *df_status = *(struct devfreq_dev_status **)ri->data;
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	if (IS_ERR_OR_NULL(df_status)) {
		pr_err("Did not save pointer to devfreq device status");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	KUNIT_EXPECT_TRUE(data->test, (int)regs_return_value(regs) == 0);

	/* In the case of protected mode, we can't rely on any of the counter values,
	 * meaning that we use the time since last sample as a proxy measure for both
	 * busy and active time.
	 */
	KUNIT_EXPECT_EQ(data->test, df_status->busy_time, df_status->total_time);

	complete(&data->test_completion);

	return 0;
}

static int ipa_get_status_gpu_reset_entry_handler(struct kretprobe_instance *ri,
						  struct pt_regs *regs)
{
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization *ipa_data;
	int ret;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	ipa_data = (struct ipa_utilization *)data->custom_data;
	ret = helper_ipa_get_status_write_cycles(ri, regs, ipa_data->active_time,
						     ipa_data->aw_switch_time);

	if (!ret)
		ret = helper_ipa_get_status_write_status(ri, regs, STATUS_RESET);

	return ret;
}

static int ipa_get_status_reset_exit_handler(struct kretprobe_instance *ri,
						 struct pt_regs *regs)
{
	struct devfreq_dev_status *df_status = *(struct devfreq_dev_status **)ri->data;
	struct panthor_governor_fixture_data *data = panthor_governor_get_active_fixture_data();
	struct ipa_utilization *ipa_data;
	unsigned long expected_busy_time;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}
	ipa_data = (struct ipa_utilization *)data->custom_data;
	expected_busy_time = (ipa_data->active_time + ipa_data->aw_switch_time) *
						  NSEC_PER_MSEC;

	/* Governor utilization function must have successfully cleared the reset
	 * and it should continue its service without error.
	 */
	KUNIT_EXPECT_TRUE(data->test, (int)regs_return_value(regs) == 0);
	KUNIT_EXPECT_EQ(data->test, df_status->busy_time, expected_busy_time);

	complete(&data->test_completion);

	return 0;
}

static int ipa_get_status_am_reset_entry_handler(struct kretprobe_instance *ri,
						 struct pt_regs *regs)
{
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization *ipa_data;
	int ret;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	ipa_data = (struct ipa_utilization *)data->custom_data;
	ret = helper_ipa_get_status_write_cycles(ri, regs, ipa_data->active_time,
						     ipa_data->aw_switch_time);

	if (!ret)
		ret = helper_ipa_get_status_write_select_cshw(ri, regs, 0);

	return ret;
}

/**
 * test_panthor_governor_ipa_control_util_fixed - Test that the utilization
 *                                                 calculation is correct
 *                                                 under a steady state.
 *
 * @test: Kunit test.
 *
 * This test validates that the utilization calculation is correct for the average
 * case: no AW changes, no protected mode entry/exit and no GPU resets.
 */
void test_panthor_governor_ipa_control_util_fixed(struct kunit *test)
{
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization ipa_data;
	struct kretprobe fixed_utilization_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_entry_handler,
		.handler = ipa_get_status_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &fixed_utilization_kprobe);
}

/**
 * test_panthor_governor_ipa_control_util_aw_switch_partial
 *
 * Test that the utilization calculation is correct when the AW_SWITCH time was a portion
 * of the total time.
 *
 * @test: Kunit test.
 *
 * Note that access window switching time must be accounted as GPU activeness.
 */
void test_panthor_governor_ipa_control_util_aw_switch_partial(struct kunit *test)
{
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization ipa_data;
	struct kretprobe aw_switch_partial_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_aw_switch_partial_entry_handler,
		.handler = ipa_get_status_aw_switch_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	ipa_data.active_time = PANTHOR_GOVERNOR_POLLING_MS_DEFAULT;
	ipa_data.aw_switch_time = PANTHOR_GOVERNOR_POLLING_MS_MIN;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &aw_switch_partial_kprobe);
}

/**
 * test_panthor_governor_ipa_control_util_aw_switch_partial_without_active
 *
 * Test that the utilization calculation is correct when the AW_SWITCH time was a portion
 * of the total time.
 *
 * @test: Kunit test.
 *
 * Note that access window switching time must be accounted as GPU activeness.
 */
void test_panthor_governor_ipa_control_util_aw_switch_partial_without_active(struct kunit *test)
{
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization ipa_data;
	struct kretprobe aw_switch_partial_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_aw_switch_partial_entry_handler,
		.handler = ipa_get_status_aw_switch_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	ipa_data.active_time = 0;
	ipa_data.aw_switch_time = PANTHOR_GOVERNOR_POLLING_MS_MIN;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &aw_switch_partial_kprobe);
}

/**
 * test_panthor_governor_ipa_control_util_protected_mode
 *
 * Test that the utilization is equivalent to the total time when a protected mode transition
 * occurs during the test period regardless the active & aw switching time.
 *
 * @test: Kunit test.
 *
 * Note that utilization must be 100% always if P.Mode transition occurs during the test period.
 * For example, P.Mode execution runs over a DevFreq polling inverval.
 * So there's neither active nor switching time.
 */
void test_panthor_governor_ipa_control_util_protected_mode(struct kunit *test)
{
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization ipa_data;
	struct kretprobe protm_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_prot_entry_handler,
		.handler = ipa_get_status_prot_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	ipa_data.active_time = 0;
	ipa_data.aw_switch_time = 0;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &protm_kprobe);
}

/**
 * test_panthor_governor_ipa_control_util_protected_mode_with_active
 *
 * Test that the utilization is equivalent to the total time when a protected mode transition
 * occurs during the test period regardless the active & aw switching time.
 *
 * @test: Kunit test.
 *
 * Note that utilization must be 100% always if P.Mode transition occurs during the test period.
 * For example, Normal mode exists without aw switching during a DevFreq polling inverval.
 */
void test_panthor_governor_ipa_control_util_protected_mode_with_active(struct kunit *test)
{
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization ipa_data;
	struct kretprobe protm_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_prot_entry_handler,
		.handler = ipa_get_status_prot_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	ipa_data.active_time = PANTHOR_GOVERNOR_POLLING_MS_MIN;
	ipa_data.aw_switch_time = 0;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &protm_kprobe);
}

/**
 * test_panthor_governor_ipa_control_util_protected_mode_with_switch
 *
 * Test that the utilization is equivalent to the total time when a protected mode transition
 * occurs during the test period regardless the active & aw switching time.
 *
 * @test: Kunit test.
 *
 * Note that utilization must be 100% always if P.Mode transition occurs during the test period.
 * For example, there's no normal mode execution but aw switching happens during
 * a DevFreq polling inverval.
 */
void test_panthor_governor_ipa_control_util_protected_mode_with_switch(struct kunit *test)
{
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct ipa_utilization ipa_data;
	struct kretprobe protm_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_prot_entry_handler,
		.handler = ipa_get_status_prot_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	ipa_data.active_time = 0;
	ipa_data.aw_switch_time = PANTHOR_GOVERNOR_POLLING_MS_MIN;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &protm_kprobe);
}

/**
 * test_panthor_governor_ipa_control_util_protected_mode_with_active_switch
 *
 * Test that the utilization is equivalent to the total time when a protected mode transition
 * occurs during the test period regardless the active & aw switching time.
 *
 * @test: Kunit test.
 *
 * Note that utilization must be 100% always if P.Mode transition occurs during the test period.
 * For example, both normal mode execution and aw switching exist during a DevFreq polling inverval.
 */
void test_panthor_governor_ipa_control_util_protected_mode_with_active_switch(struct kunit *test)
{
	struct ipa_utilization ipa_data = {
		.active_time = PANTHOR_GOVERNOR_POLLING_MS_MIN,
		.aw_switch_time = PANTHOR_GOVERNOR_POLLING_MS_MIN,
	};
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct kretprobe protm_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_prot_entry_handler,
		.handler = ipa_get_status_prot_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &protm_kprobe);
}

/**
 * test_panthor_governor_ipa_control_util_gpu_reset - Test that the utilization calculation
 *                                                     succeeds when a GPU reset occurs
 *                                                     during the sampling period.
 *
 * @test: Kunit test.
 *
 * Note that governor utilization shouldn't fail and it should report the correct utilization
 * as expected.
 */
void test_panthor_governor_ipa_control_util_gpu_reset(struct kunit *test)
{
	struct ipa_utilization ipa_data = {
		.active_time = PANTHOR_GOVERNOR_POLLING_MS_MIN,
		.aw_switch_time = 0,
	};
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct kretprobe gpu_reset_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_gpu_reset_entry_handler,
		.handler = ipa_get_status_reset_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &gpu_reset_kprobe);
}

/**
 * test_panthor_governor_ipa_control_util_am_reset - Test that the utilization calculation
 *                                                    succeeds when an AM reset occurs
 *                                                    during the sampling period.
 *
 * @test: Kunit test.
 *
 * Note that governor utilization shouldn't fail and reprogram SELECT registers if AM reset
 * is detected. Then it should report the correct utilization as expected.
 */
void test_panthor_governor_ipa_control_util_am_reset(struct kunit *test)
{
	struct ipa_utilization ipa_data = {
		.active_time = PANTHOR_GOVERNOR_POLLING_MS_MIN,
		.aw_switch_time = 0,
	};
	struct panthor_governor_fixture_data *fixture_data =
		panthor_governor_get_active_fixture_data();
	struct kretprobe am_reset_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_control_utilization",
		.entry_handler = ipa_get_status_am_reset_entry_handler,
		.handler = ipa_get_status_reset_exit_handler,
		.data_size = sizeof(struct devfreq_dev_status *),
	};

	KUNIT_ASSERT_NOT_ERR_OR_NULL_MSG(test, fixture_data, "Missing fixture data");

	fixture_data->custom_data = &ipa_data;
	helper_test_gpu_governor_ipa_utilization_kprobes(test, &am_reset_kprobe);
}
