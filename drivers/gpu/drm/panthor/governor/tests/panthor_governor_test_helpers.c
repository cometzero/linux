// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include "panthor_governor_test.h"
#include "panthor_governor_test_helpers.h"
#include "../panthor_governor_device.h"
#include "../panthor_governor_hw_access.h"
#include "../panthor_governor_ipa.h"
#include "../panthor_governor_ipa_control.h"

#include <linux/clk-provider.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/ptrace.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>
#include <linux/regulator/machine.h>
#include <linux/slab.h>
#include <linux/thermal.h>
#include <linux/version.h>
#include <kunit/platform_device.h>
#include <kunit/of.h>

KUNIT_DEFINE_ACTION_WRAPPER(put_device_wrapper, put_device, struct device *);

struct panthor_governor_fixture_data *panthor_governor_active_fixture_data;

static u32 reg_entries[] = { 0x0, 0x0, 0x0, 0x0 };
static u32 clock_cells[] = { 0x0 };
static u32 cooling_cells = cpu_to_be32(0x2);
static u32 dynamic_power_coefficient  = cpu_to_be32(4687);

#define BASE_CLOCK_FREQ_MHZ 10000000

static u32 clock_freq_10mhz = cpu_to_be32(BASE_CLOCK_FREQ_MHZ);
static u32 clock_freq_16mhz = cpu_to_be32(16000000);

static u64 opp_clock_freq_10mhz = cpu_to_be64(BASE_CLOCK_FREQ_MHZ);
static u64 opp_clock_freq_16mhz = cpu_to_be64(16000000);
static u64 opp_clock_freq_50mhz = cpu_to_be64(50000000);
static u64 opp_clock_freq_64mhz = cpu_to_be64(64000000);
static u64 opp_clock_freq_100mhz = cpu_to_be64(100000000);
static u64 opp_clock_freq_128mhz = cpu_to_be64(128000000);

static u32 regulator_fixed_voltage = cpu_to_be32(FIXED_REGULATOR_MICROVOLTS);

static u64 core_mask_10mz[] = { cpu_to_be64(CORE_MASK_LOWEST_OPP), cpu_to_be64(0x3) };
static u64 core_mask_50mz[] = { cpu_to_be64(0x3) };
static u64 core_mask_100mz[] = { cpu_to_be64(0x5) };

static u32 core_mask_10mz_thresholds[] = { cpu_to_be32(40), cpu_to_be32(100) };
static u32 core_mask_50mz_thresholds[] = { cpu_to_be32(100) };
static u32 core_mask_100mz_thresholds[] = { cpu_to_be32(100) };

/* clang-format off */
static struct panthor_governor_fixture_of panthor_gov_core_mask_opp_10mhz = {
	.node = NULL,
	.node_name = "OF_CORE_MASK_OPP_10MHZ",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_10mhz,
			.length = sizeof(opp_clock_freq_10mhz),
		},
		{
			.name = "opp-thresholds",
			.value = core_mask_10mz_thresholds,
			.length = sizeof(core_mask_10mz_thresholds),
		},
		{
			.name = "opp-core-masks",
			.value = core_mask_10mz,
			.length = sizeof(core_mask_10mz),
		},
	},
};

static struct panthor_governor_fixture_of panthor_gov_core_mask_opp_50mhz = {
	.node = NULL,
	.node_name = "OF_CORE_MASK_OPP_50MHZ",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_50mhz,
			.length = sizeof(opp_clock_freq_50mhz),
		},
		{
			.name = "opp-thresholds",
			.value = core_mask_50mz_thresholds,
			.length = sizeof(core_mask_50mz_thresholds),
		},
		{
			.name = "opp-core-masks",
			.value = core_mask_50mz,
			.length = sizeof(core_mask_50mz),
		},
	},
};

static struct panthor_governor_fixture_of panthor_gov_core_mask_opp_100mhz = {
	.node = NULL,
	.node_name = "OF_CORE_MASK_OPP_100MHZ",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_100mhz,
			.length = sizeof(opp_clock_freq_100mhz),
		},
		{
			.name = "opp-thresholds",
			.value = core_mask_100mz_thresholds,
			.length = sizeof(core_mask_100mz_thresholds),
		},
		{
			.name = "opp-core-masks",
			.value = core_mask_100mz,
			.length = sizeof(core_mask_100mz),
		},
	},
};
/* clang-format on */

static phandle core_mask_opps_phandle[] = { U32_MAX - OF_DEVICE_CORE_MASK_OPPS };

static struct panthor_governor_fixture_of *panthor_governor_of_core_mask_opps[] = {
	/* Entries are not ordered by frequency on purpose.
	 * The frequency ordering is not enforced by neither documentation nor
	 * implementation.
	 */
	&panthor_gov_core_mask_opp_50mhz,
	&panthor_gov_core_mask_opp_10mhz,
	&panthor_gov_core_mask_opp_100mhz,
};

/* clang-format off */
static struct panthor_governor_fixture_of panthor_governor_of_core_mask_opp_device = {
	.node = NULL,
	.node_name =  PANTHOR_GOVERNOR_COMPATIBLE "_core_mask_opps",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "phandle",
			.value = core_mask_opps_phandle,
			.length = sizeof(core_mask_opps_phandle),
		},
	},
};

static struct panthor_governor_fixture_of panthor_gov_opp_10mhz_fixed_voltage = {
	.node = NULL,
	.node_name = "OF_OPP_10MHZ_FIXED_VOLTAGE",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_10mhz,
			.length = sizeof(opp_clock_freq_10mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_fixed_voltage,
			.length = sizeof(regulator_fixed_voltage),
		},
	},
};

static struct panthor_governor_fixture_of panthor_gov_opp_50mhz_fixed_voltage = {
	.node = NULL,
	.node_name = "OF_OPP_50MHZ_FIXED_VOLTAGE",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_50mhz,
			.length = sizeof(opp_clock_freq_50mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_fixed_voltage,
			.length = sizeof(regulator_fixed_voltage),
		},
	},
};

static struct panthor_governor_fixture_of panthor_gov_opp_100mhz_fixed_voltage = {
	.node = NULL,
	.node_name = "OF_OPP_100MHZ_FIXED_VOLTAGE",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_100mhz,
			.length = sizeof(opp_clock_freq_100mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_fixed_voltage,
			.length = sizeof(regulator_fixed_voltage),
		},
	},
};

struct panthor_governor_fixture_of panthor_gov_opp_coregroup_16mhz_fixed_voltage = {
	.node = NULL,
	.node_name = "OF_OPP_COREGROUP_16MHZ_FIXED_VOLTAGE",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_16mhz,
			.length = sizeof(opp_clock_freq_16mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_fixed_voltage,
			.length = sizeof(regulator_fixed_voltage),
		},
	},
};

struct panthor_governor_fixture_of panthor_gov_opp_coregroup_64mhz_fixed_voltage = {
	.node = NULL,
	.node_name = "OF_OPP_COREGROUP_64MHZ_FIXED_VOLTAGE",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_64mhz,
			.length = sizeof(opp_clock_freq_64mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_fixed_voltage,
			.length = sizeof(regulator_fixed_voltage),
		},
	},
};

struct panthor_governor_fixture_of panthor_gov_opp_coregroup_128mhz_fixed_voltage = {
	.node = NULL,
	.node_name = "OF_OPP_COREGROUP_128MHZ_FIXED_VOLTAGE",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "opp-hz",
			.value = &opp_clock_freq_128mhz,
			.length = sizeof(opp_clock_freq_128mhz),
		},
		{
			.name = "opp-microvolt",
			.value = &regulator_fixed_voltage,
			.length = sizeof(regulator_fixed_voltage),
		},
	},
};
/* clang-format on */

static phandle gpu_opps_phandle[] = { U32_MAX - OF_DEVICE_OPPS };
static phandle coregroup_opps_phandle[] = { U32_MAX - OF_DEVICE_COREGROUP_OPPS };

/* OPP with fixed voltage. Suitable for 'regulator-fixed' regulator. */
static struct panthor_governor_fixture_of *panthor_governor_of_opps_fixed_voltage[] = {
	&panthor_gov_opp_10mhz_fixed_voltage,
	&panthor_gov_opp_50mhz_fixed_voltage,
	&panthor_gov_opp_100mhz_fixed_voltage,
};

struct panthor_governor_fixture_of *panthor_governor_of_coregroup_opps[] = {
	&panthor_gov_opp_coregroup_16mhz_fixed_voltage,
	&panthor_gov_opp_coregroup_64mhz_fixed_voltage,
	&panthor_gov_opp_coregroup_128mhz_fixed_voltage,
};

/* clang-format off */
static struct panthor_governor_fixture_of panthor_governor_of_opp_device = {
	.node = NULL,
	.node_name =  "test_governor_gpu_opps",
	.compatibles = {"operating-points-v2"},
	.num_compatibles = 1,
	.properties = {
		{
			.name = "phandle",
			.value = gpu_opps_phandle,
			.length = sizeof(gpu_opps_phandle),
		},
	},
};

struct panthor_governor_fixture_of panthor_governor_of_coregroup_opp_device = {
	.node = NULL,
	.node_name =  "test_governor_coregroup_opps",
	.compatibles = {"operating-points-v2"},
	.num_compatibles = 1,
	.properties = {
		{
			.name = "phandle",
			.value = coregroup_opps_phandle,
			.length = sizeof(coregroup_opps_phandle),
		},
	},
};
/* clang-format on */

static phandle clock_phandle[] = { U32_MAX - OF_DEVICE_CLOCK };
static phandle coregroup_clock_phandle[] = { U32_MAX - OF_DEVICE_COREGROUP_CLOCK };

/* clang-format off */
static struct panthor_governor_fixture_of panthor_governor_of_clock_device = {
	.node = NULL,
	.node_name = "test_governor_gpu_clock",
	.compatibles = {"fixed-clock"},
	.num_compatibles = 1,
	.properties = {
		{
			.name = "clock-output-names",
			.value = CLOCK_NAME,
			.length = sizeof(CLOCK_NAME),
		},
		{
			.name = "clock-frequency",
			.value = &clock_freq_10mhz,
			.length = sizeof(clock_freq_10mhz),
		},
		{
			.name = "phandle",
			.value = clock_phandle,
			.length = sizeof(clock_phandle),
		},
		{
			.name = "#clock-cells",
			.value = clock_cells,
			.length = sizeof(clock_cells),
		},
	},
};

struct panthor_governor_fixture_of panthor_governor_of_coregroup_clock_device = {
	.node = NULL,
	.node_name = "test_governor_coregroup_clock",
	.compatibles = {"fixed-clock"},
	.num_compatibles = 1,
	.properties = {
		{
			.name = "clock-output-names",
			.value = "test_governor_coregroup_clock",
			.length = sizeof("test_governor_coregroup_clock"),
		},
		{
			.name = "clock-frequency",
			.value = &clock_freq_16mhz,
			.length = sizeof(clock_freq_16mhz),
		},
		{
			.name = "phandle",
			.value = coregroup_clock_phandle,
			.length = sizeof(coregroup_clock_phandle),
		},
		{
			.name = "#clock-cells",
			.value = clock_cells,
			.length = sizeof(clock_cells),
		},
	},
};
/* clang-format on */

phandle gpu_device_phandle[] = { GOVERNOR_PHANDLE_VALUE };

static phandle gpu_reg_phandle[] = { U32_MAX - OF_DEVICE_GPU_REG };

/* clang-format off */
static struct panthor_governor_fixture_of panthor_governor_of_gpu_device = {
	.node = NULL,
	.node_name = TEST_GPU_GOVERNOR_NODE_NAME,
	.compatibles = {PANTHOR_GOVERNOR_COMPATIBLE, "simple-bus"},
	.num_compatibles = 2,
	.properties = {
		{
			.name = "reg",
			.value = reg_entries,
			.length = sizeof(reg_entries),
		},
		{
			.name = "core-mask-operating-points",
			.value = core_mask_opps_phandle,
			.length = sizeof(core_mask_opps_phandle),
		},
		{
			.name = "operating-points-v2",
			.value = gpu_opps_phandle,
			.length = sizeof(gpu_opps_phandle),
		},
		{
			.name = "clock-names",
			.value = CLOCK_NAME,
			.length = sizeof(CLOCK_NAME),
		},
		{
			.name = "#cooling-cells",
			.value = &cooling_cells,
			.length = sizeof(cooling_cells),
		},
		{
			.name = "dynamic-power-coefficient",
			.value = &dynamic_power_coefficient,
			.length = sizeof(dynamic_power_coefficient),
		},
		{
			.name = "phandle",
			.value = gpu_device_phandle,
			.length = sizeof(gpu_device_phandle),
		},
	},
};

struct panthor_governor_fixture_of panthor_governor_of_coregroup_device = {
	.node = NULL,
	.node_name = "test_governor_coregroup",
	.compatibles = {PANTHOR_GOVERNOR_COMPATIBLE},
	.num_compatibles = 1,
	.properties = {
		{
			.name = "operating-points-v2",
			.value = coregroup_opps_phandle,
			.length = sizeof(coregroup_opps_phandle),
		},
		{
			.name = "clocks",
			.value = coregroup_clock_phandle,
			.length = sizeof(coregroup_clock_phandle),
		},
		{
			.name = "clock-names",
			.value = "cg",
			.length = sizeof("cg"),
		},
	},
};

static struct panthor_governor_fixture_of gpu_regulator_of = {
	.node = NULL,
	.node_name = PANTHOR_GOVERNOR_COMPATIBLE "_gpu_supply",
	.compatibles = { "regulator-fixed" },
	.num_compatibles = 1,
	.properties = {
		{
			.name = "regulator-name",
			.value = CLOCK_NAME,
			.length = sizeof(CLOCK_NAME),
		},
		{
			.name = "regulator-min-microvolt",
			.value = &regulator_fixed_voltage,
			.length = sizeof(regulator_fixed_voltage),
		},
		{
			.name = "regulator-max-microvolt",
			.value = &regulator_fixed_voltage,
			.length = sizeof(regulator_fixed_voltage),
		},
		{
			.name = "phandle",
			.value = gpu_reg_phandle,
			.length = sizeof(gpu_reg_phandle),
		},
	}
};
/* clang-format on */

struct property gpu_clk_prop = {
	.name = "clocks",
	.value = clock_phandle,
	.length = sizeof(clock_phandle),
};

struct property gpu_regulator_prop = {
	.name = "dummy-supply",
	.value = gpu_reg_phandle,
	.length = sizeof(gpu_reg_phandle),
};

struct property *gpu_node_props_default[] = { &gpu_clk_prop };
struct property *gpu_node_props[] = { &gpu_clk_prop, &gpu_regulator_prop };


static struct panthor_governor_devicetree coregroup_overlay = {
	.root_devs = {
		.opp_node = &panthor_governor_of_coregroup_opp_device,
		.clk = &panthor_governor_of_coregroup_clock_device,
		.gpu_node = &panthor_governor_of_coregroup_device,
	},
	.dev_nodes = {
		.opps = panthor_governor_of_coregroup_opps,
		.nr_opps = ARRAY_SIZE(panthor_governor_of_coregroup_opps),
	},
	.children = NULL,
	.num_children = 0,
};

static struct panthor_governor_devicetree default_overlay = {
	.root_devs = {
		.core_mask_opp_node = &panthor_governor_of_core_mask_opp_device,
		.opp_node = &panthor_governor_of_opp_device,
		.clk = &panthor_governor_of_clock_device,
		.gpu_node = &panthor_governor_of_gpu_device,
		.gpu_props = gpu_node_props_default,
		.nr_props = ARRAY_SIZE(gpu_node_props_default),
	},
	.dev_nodes = {
		.core_mask_opps = panthor_governor_of_core_mask_opps,
		.nr_core_mask_opps = ARRAY_SIZE(panthor_governor_of_core_mask_opps),
		.opps = panthor_governor_of_opps_fixed_voltage,
		.nr_opps = ARRAY_SIZE(panthor_governor_of_opps_fixed_voltage),
	},
	.children = &coregroup_overlay,
	.num_children = 1,
};

static int panthor_governor_device_probe(struct platform_device *pdev)
{
	if (!pdev->dev.of_node)
		return 0;

	if (!strcmp(pdev->dev.of_node->full_name, "test_governor_gpu"))
		panthor_governor_active_fixture_data->pdev_gpu = pdev;
	else if (!strcmp(pdev->dev.of_node->full_name, "test_governor_coregroup"))
		panthor_governor_active_fixture_data->pdev_coregroup = pdev;

	return 0;
}

static void panthor_governor_device_remove(struct platform_device *pdev)
{
	if (!pdev->dev.of_node)
		return;

	if (!strcmp(pdev->dev.of_node->full_name, "test_governor_gpu"))
		panthor_governor_active_fixture_data->pdev_gpu = NULL;
	else if (!strcmp(pdev->dev.of_node->full_name, "test_governor_coregroup"))
		panthor_governor_active_fixture_data->pdev_coregroup = NULL;
}

static const struct of_device_id panthor_governor_device_of_match[] = {
	{ .compatible = PANTHOR_GOVERNOR_COMPATIBLE },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, panthor_governor_device_of_match);

static const struct dev_pm_ops panthor_governor_pm_ops = {
	.prepare = panthor_governor_prepare,
	.runtime_suspend = panthor_governor_suspend,
	.runtime_resume = panthor_governor_resume,
	.suspend = panthor_governor_suspend,
	.resume = panthor_governor_resume,
};

static struct platform_driver panthor_governor_device_platdrv = {
	.probe = panthor_governor_device_probe,
	.remove = panthor_governor_device_remove,
	.driver = {
		.name = PANTHOR_GOVERNOR_COMPATIBLE,
		.pm = pm_ptr(&panthor_governor_pm_ops),
		.of_match_table = panthor_governor_device_of_match,
	},
};

struct panthor_governor_fixture_data *panthor_governor_get_active_fixture_data(void)
{
	return panthor_governor_active_fixture_data;
}

/* clang-format off */
void panthor_governor_set_active_fixture_data(struct panthor_governor_fixture_data
		*data)
{
	panthor_governor_active_fixture_data = data;
}
/* clang-format on */

void panthor_governor_platform_driver_register(struct kunit *test)
{
	struct platform_device *pdev;
	DECLARE_COMPLETION_ONSTACK(comp);
	struct panthor_governor_fixture_data *data;
	struct device_node *np = of_find_node_by_name(NULL, TEST_GPU_GOVERNOR_NODE_NAME);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, np);
	of_node_put_kunit(test, np);

	pdev = of_find_device_by_node(np);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	kunit_add_action_assert(test, put_device, &pdev->dev);

	KUNIT_ASSERT_EQ(test, 0, kunit_platform_device_prepare_wait_for_probe(test, pdev, &comp));
	KUNIT_EXPECT_EQ(test, 0,
			kunit_platform_driver_register(test, &panthor_governor_device_platdrv));
	KUNIT_EXPECT_NE(test, 0, wait_for_completion_timeout(&comp, 3 * HZ));

	data = panthor_governor_get_active_fixture_data();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data->pdev_gpu);
}

static int helper_ipa_control_status_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();
	struct panthor_governor_ipa_client *client =
		(struct panthor_governor_ipa_client *)regs_get_kernel_argument(regs, 0);
	const u32 flags = (u32)regs_get_kernel_argument(regs, 1);
	const bool wait_active = regs_get_kernel_argument(regs, 2);
	long status, old_status;

	if (IS_ERR_OR_NULL(data)) {
		pr_err("IPA control status helper called outside of test fixture lifetime");
		return -EINVAL;
	}

	if (IS_ERR_OR_NULL(client)) {
		pr_err("No active client on status call");
		return -EINVAL;
	}

	if ((data->reg + GOV_IPA_CONTROL) != client->reg) {
		pr_info("Skipping IPA control status handler, different clients");
		return -EINVAL;
	}

	old_status = readl(data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_STATUS);

	status = old_status & ~(STATUS_COMMAND_ACTIVE | STATUS_TIMER_ACTIVE | STATUS_AUTO_ACTIVE |
				STATUS_TIMER_ENABLED);

	if (wait_active && (flags & STATUS_TIMER_ENABLED))
		status |= STATUS_TIMER_ENABLED;

	if (wait_active &&
	    (flags & (STATUS_COMMAND_ACTIVE | STATUS_TIMER_ACTIVE | STATUS_AUTO_ACTIVE)))
		status |= STATUS_COMMAND_ACTIVE;

	pr_debug("IPA STATUS: (flags=0x%x, wait_active=%d), status change 0x%lx => 0x%lx\n", flags,
		wait_active, old_status, status);

	writel(status, data->reg + GOV_IPA_CONTROL + GOV_IPA_CONTROL_STATUS);

	return 0;
}

static int panthor_governor_of_property_add(struct of_changeset *cset,
					     struct device_node *np,
					     const struct property *pp)
{
	struct property *new_pp;

	new_pp = kzalloc(sizeof(*new_pp), GFP_KERNEL);
	if (!new_pp)
		return -ENOMEM;

	new_pp->name = kstrdup(pp->name, GFP_KERNEL);
	new_pp->value = kmemdup(pp->value, pp->length, GFP_KERNEL);
	new_pp->length = pp->length;
	if (!new_pp->name || !new_pp->value)
		goto err_free;

	/* mark the property as dynamic */
	of_property_set_flag(new_pp, OF_DYNAMIC);

	of_changeset_add_property(cset, np, new_pp);

	return 0;

 err_free:
	kfree(new_pp->name);
	kfree(new_pp->value);
	kfree(new_pp);

	return -ENOMEM;
}

static int panthor_governor_dt_init_node(struct of_changeset *cset,
					       struct panthor_governor_devicetree *dt,
					       struct device_node *parent)
{
	size_t i, child_index = 0;
	int err = 0;

	if (dt->root_devs.core_mask_opp_node) {
		err = panthor_governor_of_entries_init(
			cset, &dt->root_devs.core_mask_opp_node, 1, of_root);

		if (err)
			return err;
	}

	if (dt->root_devs.opp_node) {
		err = panthor_governor_of_entries_init(cset, &dt->root_devs.opp_node, 1,
							     of_root);

		if (err)
			return err;
	}

	if (dt->root_devs.clk) {
		err = panthor_governor_of_entries_init(cset, &dt->root_devs.clk, 1, of_root);

		if (err)
			return err;
	}

	if (dt->root_devs.regulator) {
		err = panthor_governor_of_entries_init(cset, &dt->root_devs.regulator, 1,
							     of_root);

		if (err)
			return err;
	}

	if (dt->root_devs.core_mask_opp_node && dt->dev_nodes.core_mask_opps &&
	    dt->dev_nodes.nr_core_mask_opps) {
		err = panthor_governor_of_entries_init(
			cset, dt->dev_nodes.core_mask_opps, dt->dev_nodes.nr_core_mask_opps,
			dt->root_devs.core_mask_opp_node->node);

		if (err)
			return err;
	}

	if (dt->root_devs.ipa_node) {
		err = panthor_governor_of_entries_init(cset, &dt->root_devs.ipa_node, 1,
							     of_root);

		if (err)
			return err;
	}

	if (dt->root_devs.gpu_node) {
		err = panthor_governor_of_entries_init(cset, &dt->root_devs.gpu_node, 1,
							     parent);

		if (err)
			return err;
	}

	if (dt->root_devs.gpu_node && dt->root_devs.gpu_props && dt->root_devs.nr_props) {
		for (i = 0; i < dt->root_devs.nr_props; i++) {
			struct property *prop = dt->root_devs.gpu_props[i];

			if (!prop)
				break;

			of_property_set_flag(prop, OF_DYNAMIC);
			panthor_governor_of_property_add(cset, dt->root_devs.gpu_node->node, prop);
		}
	}

	if (dt->root_devs.opp_node && dt->dev_nodes.opps && dt->dev_nodes.nr_opps) {
		err = panthor_governor_of_entries_init(cset, dt->dev_nodes.opps,
							     dt->dev_nodes.nr_opps,
							     dt->root_devs.opp_node->node);

		if (err)
			return err;
	}

	if (dt->root_devs.ipa_node && dt->dev_nodes.ipa_model) {
		err = panthor_governor_of_entries_init(cset, &dt->dev_nodes.ipa_model, 1,
							     dt->root_devs.ipa_node->node);

		if (err)
			return err;
	}

	if (dt->root_devs.thermal_sensor) {
		err = panthor_governor_of_entries_init(cset, &dt->root_devs.thermal_sensor, 1,
							     of_root);

		if (err)
			return err;
	}

	if (dt->root_devs.thermal_zones) {
		err = panthor_governor_of_entries_init(cset, &dt->root_devs.thermal_zones, 1,
							     of_root);

		if (err)
			return err;
	}

	if (dt->root_devs.thermal_zones && dt->dev_nodes.thermal_zones &&
	    dt->dev_nodes.nr_thermal_zones) {
		err = panthor_governor_of_entries_init(
			cset, dt->dev_nodes.thermal_zones, dt->dev_nodes.nr_thermal_zones,
			dt->root_devs.thermal_zones->node);

		if (err)
			return err;

		if (dt->root_devs.thermal_trips && dt->dev_nodes.thermal_trips &&
		    dt->dev_nodes.thermal_zone0_trip0) {
			err = panthor_governor_of_entries_init(
				cset,
				&dt->root_devs.thermal_trips,
				1,
				dt->dev_nodes.thermal_zones[0]->node);

			if (err)
				return err;

			err = panthor_governor_of_entries_init(
				cset,
				dt->dev_nodes.thermal_trips,
				dt->dev_nodes.nr_thermal_trips,
				dt->root_devs.thermal_trips->node);

			if (err)
				return err;

			err = panthor_governor_of_entries_init(
				cset,
				&dt->dev_nodes.thermal_zone0_trip0,
				1,
				dt->dev_nodes.thermal_trips[0]->node);

			if (err)
				return err;
		}

		if (dt->root_devs.thermal_cooling_maps && dt->dev_nodes.thermal_cooling_maps &&
		    dt->dev_nodes.thermal_zone0_cooling_map0) {

			err = panthor_governor_of_entries_init(
				cset,
				&dt->root_devs.thermal_cooling_maps,
				1,
				dt->dev_nodes.thermal_zones[0]->node);

			if (err)
				return err;

			err = panthor_governor_of_entries_init(
				cset,
				dt->dev_nodes.thermal_cooling_maps,
				dt->dev_nodes.nr_thermal_cooling_maps,
				dt->root_devs.thermal_cooling_maps->node);

			if (err)
				return err;

			err = panthor_governor_of_entries_init(
				cset,
				&dt->dev_nodes.thermal_zone0_cooling_map0,
				1,
				dt->dev_nodes.thermal_cooling_maps[0]->node);

			if (err)
				return err;
		}
	}

	if (dt->num_children > 0) {
		for (child_index = 0; child_index < dt->num_children; child_index++) {
			err = panthor_governor_dt_init_node(cset, &dt->children[child_index],
								  dt->root_devs.gpu_node->node);

			if (err)
				return err;
		}
	}

	return err;
}

int panthor_governor_dt_init(struct panthor_governor_fixture *fixture,
			     struct panthor_governor_devicetree *dt,
			     struct device_node *parent)
{
	struct of_changeset *cset = &fixture->wrapped_data.cset;
	struct kretprobe *ipa_status = &fixture->wrapped_data.ipa_status;
	int err;

	*ipa_status = (struct kretprobe){
		.entry_handler = helper_ipa_control_status_entry,
		.kp.symbol_name = "panthor_governor_ipa_control_status_condition",
	};

	err = register_kretprobe(ipa_status);
	if (err)
		return err;

	of_changeset_init(cset);

	err = panthor_governor_dt_init_node(cset, dt, parent);
	if (err)
		goto rollback_dt_init_node;

	err = of_changeset_apply(cset);
	if (err)
		goto rollback_changeset_apply;

	return err;

rollback_changeset_apply:
	of_changeset_revert(cset);
rollback_dt_init_node:
	of_changeset_destroy(cset);

	return err;
}

void panthor_governor_dt_term(struct panthor_governor_fixture *fixture)
{
	struct of_changeset *cset = &fixture->wrapped_data.cset;
	struct kretprobe *ipa_status = &fixture->wrapped_data.ipa_status;

	of_changeset_revert(cset);
	unregister_kretprobe(ipa_status);
	of_changeset_destroy(cset);
}

int panthor_governor_of_entries_init(struct of_changeset *cset,
					   struct panthor_governor_fixture_of **of_entries,
					   u64 of_entries_count, struct device_node *parent)
{
	int ret = 0;
	int i, j;

	for (i = 0; i < of_entries_count; i++) {
		of_entries[i]->node = kzalloc(sizeof(*of_entries[i]->node), GFP_KERNEL);
		if (IS_ERR_OR_NULL(of_entries[i]->node)) {
			ret = -ENOMEM;
			break;
		}

		of_node_init(of_entries[i]->node);

		of_node_set_flag(of_entries[i]->node, OF_DYNAMIC);

		of_entries[i]->node->full_name = kstrdup(of_entries[i]->node_name, GFP_KERNEL);
		of_entries[i]->node->parent = parent;

		if (of_entries[i]->num_compatibles)
			ret = of_changeset_add_prop_string_array(cset, of_entries[i]->node,
								 "compatible",
								 of_entries[i]->compatibles,
								 of_entries[i]->num_compatibles);

		if (ret)
			break;

		for (j = 0; j < ARRAY_SIZE(of_entries[i]->properties); j++) {
			if (!of_entries[i]->properties[j].length)
				continue;

			ret = panthor_governor_of_property_add(cset,
								of_entries[i]->node,
								&of_entries[i]->properties[j]);
			if (ret)
				return ret;
		}

		ret = of_changeset_attach_node(cset, of_entries[i]->node);
		if (ret)
			return ret;
	}

	return ret;
}

int panthor_governor_of_init(struct panthor_governor_fixture *fixture)
{
	return panthor_governor_dt_init(fixture, &default_overlay, of_root);
}

void panthor_governor_of_term(struct panthor_governor_fixture *fixture)
{
	panthor_governor_dt_term(fixture);
}

int helper_ioremap_init(struct platform_device *pdev)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(&pdev->dev);

	/* ToDo: GPUKMD-2471
	 * Will update for multiple AM_GOVERNOR_PT pages.
	 * Current only one page is supported to pass tests.
	 */
	mdev->nr_regs = 1;
	mdev->gov_reg = devm_kzalloc(mdev->dev, sizeof(*mdev->gov_reg) * mdev->nr_regs, GFP_KERNEL);
	if (!mdev->gov_reg)
		return -ENOMEM;

	mdev->gov_reg[0] = panthor_governor_active_fixture_data->reg;

	gpu_writeq((GOV_FEATURE_IPA_CONTROL | GOV_FEATURE_CORE_MASK),
		    mdev->gov_reg[0] + GOV_FEATURES);

	writel(U32_MAX, mdev->gov_reg[0] + GOV_IPA_CONTROL_STATUS);

	return 0;
}

void helper_ioremap_term(struct platform_device *pdev)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(&pdev->dev);

	mdev->gov_reg[0] = NULL;
	mdev->gov_reg = NULL;
}

u64 helper_ms_to_gpu_cycles(u64 time_ms, u64 gpu_freq)
{
	return div_u64(gpu_freq * time_ms * NSEC_PER_MSEC, NSEC_PER_SEC);
}

static void register_driver(struct kunit *test, const char *node_name,
			    struct platform_driver *driver)
{
	struct platform_device *pdev;
	DECLARE_COMPLETION_ONSTACK(comp);
	struct device_node *np = of_find_node_by_name(NULL, node_name);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, np);
	of_node_put_kunit(test, np);

	pdev = of_find_device_by_node(np);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	kunit_add_action_assert(test, put_device, &pdev->dev);

	KUNIT_ASSERT_EQ(test, 0, kunit_platform_device_prepare_wait_for_probe(test, pdev, &comp));
	KUNIT_EXPECT_EQ(test, 0,
			kunit_platform_driver_register(test,
						       driver));
	KUNIT_EXPECT_NE(test, 0, wait_for_completion_timeout(&comp, 3 * HZ));
}

static int panthor_governor_thermal_get_temp(struct thermal_zone_device *tz, int *temp)
{
	return 0;
}

static const struct thermal_zone_device_ops panthor_governor_thermal_ops = {
	.get_temp = panthor_governor_thermal_get_temp,
};

static int panthor_governor_thermal_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_zone_device *tz;

	tz = devm_thermal_of_zone_register(dev, 0, NULL, &panthor_governor_thermal_ops);
	if (IS_ERR(tz)) {
		dev_err(dev, "Thermal zone registration failed, err %ld ", PTR_ERR(tz));
		return PTR_ERR(tz);
	}

	dev_dbg(dev, "Thermal zone is successfully registered");
	return 0;
}

static void panthor_governor_thermal_remove(struct platform_device *pdev)
{
}

static const struct of_device_id panthor_governor_thermal_of_match[] = {
	{ .compatible = TEST_THERMAL_SENSOR_COMPATIBLE, },
	{},
};
MODULE_DEVICE_TABLE(of, panthor_governor_thermal_of_match);

static struct platform_driver panthor_governor_thermal_sensor_platdrv = {
	.probe		= panthor_governor_thermal_probe,
	.remove		= panthor_governor_thermal_remove,
	.driver = {
		.name = "panthor-governor-fake-thermal-driver",
		.of_match_table = panthor_governor_thermal_of_match,
	},
};

void panthor_governor_thermal_driver_register(struct kunit *test)
{
	struct thermal_zone_device *tzd;

	register_driver(test, TEST_THERMAL_SENSOR_NAME, &panthor_governor_thermal_sensor_platdrv);

	/* Check if thermal zone has been registered. */
	tzd = thermal_zone_get_zone_by_name(THERMAL_ZONE0_NAME);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tzd);
}

struct flex_clk {
	struct clk_hw hw;
	unsigned long rate;
};

static long flex_clk_round_rate(struct clk_hw *hw, unsigned long rate,
				unsigned long *parent_rate)
{
	return rate;
}

static unsigned long flex_clk_recalc_rate(struct clk_hw *hw,
					  unsigned long parent_rate)
{
	struct flex_clk *flex = container_of(hw, struct flex_clk, hw);

	return flex->rate;
}

static int flex_clk_set_rate(struct clk_hw *hw, unsigned long rate,
			     unsigned long parent_rate)
{
	struct flex_clk *flex = container_of(hw, struct flex_clk, hw);

	flex->rate = rate;

	return 0;
}


const struct clk_ops flex_clk_ops = {
	.round_rate = flex_clk_round_rate,
	.recalc_rate = flex_clk_recalc_rate,
	.set_rate = flex_clk_set_rate,
};

static struct clk_hw *flex_clk_register(struct device_node *np, const char *name,
					unsigned long initial_rate)
{
	struct flex_clk *flex;
	struct clk_init_data init = {};
	int ret;

	flex = kzalloc(sizeof(*flex), GFP_KERNEL);
	if (!flex)
		return ERR_PTR(-ENOMEM);

	init.name = name;
	init.ops = &flex_clk_ops;

	flex->rate = initial_rate;
	flex->hw.init = &init;

	ret = of_clk_hw_register(np, &flex->hw);
	if (ret) {
		kfree(flex);
		return ERR_PTR(ret);
	}

	return &flex->hw;
}

static void flex_clk_unregister(struct clk_hw *hw)
{
	struct flex_clk *flex = container_of(hw, struct flex_clk, hw);

	clk_hw_unregister(hw);
	kfree(flex);
}

static int panthor_governor_clock_flex_probe(struct platform_device *pdev)
{
	struct device_node *node = pdev->dev.of_node;
	const char *clk_name = node->name;
	struct clk_hw *hw;
	u32 rate;
	int ret;

	if (of_property_read_u32(node, "clock-frequency", &rate))
		return -EINVAL;

	of_property_read_string(node, "clock-output-names", &clk_name);

	hw = flex_clk_register(node, clk_name, rate);
	if (IS_ERR(hw))
		return PTR_ERR(hw);

	ret = of_clk_add_hw_provider(node, of_clk_hw_simple_get, hw);
	if (ret) {
		flex_clk_unregister(hw);
		return ret;
	}

	platform_set_drvdata(pdev, hw);

	return 0;
}

static void panthor_governor_clock_flex_remove(struct platform_device *pdev)
{
	struct clk_hw *hw = platform_get_drvdata(pdev);

	of_clk_del_provider(pdev->dev.of_node);
	flex_clk_unregister(hw);
}

static const struct of_device_id panthor_governor_clock_flex_of_match[] = {
	{ .compatible = TEST_CLOCK_FLEX_COMPATIBLE, },
	{},
};
MODULE_DEVICE_TABLE(of, panthor_governor_clock_flex_of_match);

static struct platform_driver panthor_governor_clock_flex_platdrv = {
	.probe		= panthor_governor_clock_flex_probe,
	.remove		= panthor_governor_clock_flex_remove,
	.driver = {
		.name = "panthor-governor-clock-flex-driver",
		.of_match_table = panthor_governor_clock_flex_of_match,
	},
};

void panthor_governor_clock_flex_driver_register(struct kunit *test)
{
	register_driver(test, TEST_CLOCK_FLEX_NAME, &panthor_governor_clock_flex_platdrv);
}

struct flex_regulator_data {
	struct regulator_desc desc;
	struct regulator_dev *rdev;
	unsigned long voltage;
};

static int flex_regulator_get_voltage(struct regulator_dev *dev)
{
	struct flex_regulator_data *flex_regulator = rdev_get_drvdata(dev);

	return flex_regulator->voltage;
}

static int flex_regulator_set_voltage(struct regulator_dev *dev, int min_uV,
					 int max_uV, unsigned int *selector)
{
	struct flex_regulator_data *flex_regulator = rdev_get_drvdata(dev);

	flex_regulator->voltage = min_uV;

	return 0;
}

static const struct regulator_ops flex_regulator_ops = {
	.get_voltage = flex_regulator_get_voltage,
	.set_voltage = flex_regulator_set_voltage,
};

static int panthor_governor_regulator_flex_probe(struct platform_device *pdev)
{
	struct flex_regulator_data *flex_regulator;
	struct regulator_config config = { };
	int ret;

	flex_regulator = devm_kzalloc(&pdev->dev, sizeof(*flex_regulator), GFP_KERNEL);
	if (!flex_regulator)
		return -ENOMEM;

	config.dev = &pdev->dev;
	config.init_data =  of_get_regulator_init_data(&pdev->dev, pdev->dev.of_node,
						       &flex_regulator->desc);
	if (!config.init_data)
		return -EINVAL;

	config.driver_data = flex_regulator;
	config.of_node = pdev->dev.of_node;

	flex_regulator->desc.name = devm_kstrdup(&pdev->dev,
						 config.init_data->constraints.name,
						 GFP_KERNEL);
	if (flex_regulator->desc.name == NULL) {
		dev_err(&pdev->dev, "Failed to allocate supply name\n");
		return -ENOMEM;
	}

	flex_regulator->desc.type = REGULATOR_VOLTAGE;
	flex_regulator->desc.owner = THIS_MODULE;
	flex_regulator->desc.ops =  &flex_regulator_ops;
	flex_regulator->desc.continuous_voltage_range = true;

	flex_regulator->voltage = config.init_data->constraints.min_uV;

	flex_regulator->rdev = devm_regulator_register(&pdev->dev, &flex_regulator->desc,
						       &config);
	if (IS_ERR(flex_regulator->rdev)) {
		ret = PTR_ERR(flex_regulator->rdev);
		pr_err("Failed to register regulator: %d\n", ret);
		kfree(flex_regulator);
		return ret;
	}

	platform_set_drvdata(pdev, flex_regulator);

	return 0;
}

static const struct of_device_id panthor_governor_regulator_flex_of_match[] = {
	{ .compatible = TEST_REGULATOR_FLEX_COMPATIBLE, },
	{},
};
MODULE_DEVICE_TABLE(of, panthor_governor_regulator_flex_of_match);

static struct platform_driver panthor_governor_regulator_flex_platdrv = {
	.probe		= panthor_governor_regulator_flex_probe,
	.driver = {
		.name = "panthor-governor-regulator-flex-driver",
		.of_match_table = panthor_governor_regulator_flex_of_match,
	},
};

void panthor_governor_regulator_flex_driver_register(struct kunit *test)
{
	register_driver(test, TEST_REGULATOR_FLEX_NAME, &panthor_governor_regulator_flex_platdrv);
}

void panthor_governor_set_base_overlay(struct panthor_governor_devicetree *overlay)
{
	overlay->root_devs.core_mask_opp_node = &panthor_governor_of_core_mask_opp_device;
	overlay->root_devs.opp_node = &panthor_governor_of_opp_device;
	overlay->root_devs.clk = &panthor_governor_of_clock_device;
	overlay->root_devs.regulator = &gpu_regulator_of;
	overlay->root_devs.gpu_node = &panthor_governor_of_gpu_device;
	overlay->root_devs.gpu_props = gpu_node_props;
	overlay->root_devs.nr_props = ARRAY_SIZE(gpu_node_props);

	overlay->dev_nodes.core_mask_opps = panthor_governor_of_core_mask_opps;
	overlay->dev_nodes.nr_core_mask_opps = ARRAY_SIZE(panthor_governor_of_core_mask_opps);
	overlay->dev_nodes.opps = panthor_governor_of_opps_fixed_voltage;
	overlay->dev_nodes.nr_opps = ARRAY_SIZE(panthor_governor_of_opps_fixed_voltage);
}
