// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include "panthor_governor_test.h"
#include "panthor_governor_test_device.h"
#include "panthor_governor_test_helpers.h"
#include "panthor_governor_test_power_model.h"

#include "../panthor_governor_core_mask.h"
#include "../panthor_governor_device.h"
#include "../panthor_governor_hw_access.h"
#include "../panthor_governor_ipa.h"
#include "../panthor_governor_ipa_control.h"
#include "../panthor_governor_ipa_power.h"

#include <linux/types.h>

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/devfreq_cooling.h>
#include <linux/device.h>
#include <linux/hrtimer.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/math64.h>
#include <linux/pm_runtime.h>

#define GOV_IPA_CONTROL_TILER_PRIMASSY_POS_SHADER_WAIT (64)
#define GOV_IPA_CONTROL_TILER_IDVS_POS_SHAD_STALL (23)

#define GOV_IPA_CONTROL_MEMSYS_L2_EXT_WRITE (42)
#define GOV_IPA_CONTROL_MEMSYS_L2_EXT_WRITE_NOSNP_FULL (43)
#define GOV_IPA_CONTROL_MEMSYS_L2_RD_MSG_IN_STALL (17)
#define GOV_IPA_CONTROL_MEMSYS_L2_RD_MSG_OUT (22)

#define GOV_IPA_CONTROL_SC_EXEC_INSTR_FMA (27)
#define GOV_IPA_CONTROL_SC_EXEC_INSTR_SLOT1 (118)
#define GOV_IPA_CONTROL_SC_EXEC_ISSUE_SLOT_ANY (119)
#define GOV_IPA_CONTROL_SC_EXEC_STARVE_ARITH (33)
#define GOV_IPA_CONTROL_SC_RT_RAYS_STARTED (84)
#define GOV_IPA_CONTROL_SC_TEX_CFCH_NUM_L1_CT_OPERATIONS (90)
#define GOV_IPA_CONTROL_SC_TEX_TFCH_CLK_STALLED (37)

#define REF_MODEL_SCALE_IDX (0)
#define REF_MODEL_REF_VOLT_IDX (1)
#define REF_MODEL_NR_WEIGHTS_IDX (2)
#define REF_MODEL_WEIGHTS_IDX (3)

#define TIMEOUT_GET_REAL_POWER_JIFFIES (__msecs_to_jiffies(1000))

KUNIT_DEFINE_ACTION_WRAPPER(panthor_governor_dt_term_wrapper,
							panthor_governor_dt_term,
							struct panthor_governor_fixture *);
KUNIT_DEFINE_ACTION_WRAPPER(panthor_governor_device_term_wrapper,
			    panthor_governor_device_term,
			    struct platform_device *);
KUNIT_DEFINE_ACTION_WRAPPER(panthor_governor_device_unregister_wrapper,
			    panthor_governor_device_unregister,
			    struct platform_device *);

static u32 scale = cpu_to_be32(1);
static u32 upscale = cpu_to_be32(100);
static u32 reference_voltage = cpu_to_be32(550);
static u32 num_model_weights = cpu_to_be32(1);
static u32 simple_model_weights[] = { 0, 0, 0 };
static phandle power_model_phandle[] = { U32_MAX - OF_DEVICE_POWER_MODEL };
static u32 cycle_threshold = cpu_to_be32(0);

/* Note that the phandle field is needed in the definition of the
 * device tree.
 */
/* clang-format off */
struct panthor_governor_fixture_of power_model_toplevel = {
	.node = NULL,
	.node_name = "power-model",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "phandle",
			.value = power_model_phandle,
			.length = sizeof(power_model_phandle),
		},
		{
			.name = "threshold-cycles",
			.value = &cycle_threshold,
			.length = sizeof(cycle_threshold),
		},
	},
};

struct panthor_governor_fixture_of power_model_incomplete = {
	.node = NULL,
	.node_name = "power-model",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "phandle",
			.value = power_model_phandle,
			.length = sizeof(power_model_phandle),
		},
	},
};
/* clang-format on */

static struct panthor_governor_fixture_of ipa_model_base = {
	.node = NULL,
	.node_name = "ipa-model",
	.compatibles = { 0 },
	.num_compatibles = 0,
};
/* clang-format on */

static struct property power_model_phandle_prop = {
	.name = "power-model",
	.value = power_model_phandle,
	.length = sizeof(power_model_phandle),
};

struct property *gpu_node_props_with_power_model[] = { &gpu_clk_prop,
						       &power_model_phandle_prop,
						       &gpu_regulator_prop };

struct model_entry {
	enum ipa_block_type block;
	u8 counter;
	s64 weight;
};

/* Thermal zone related overlay nodes are defined as follows:
 *
 *	test_thermal_sensor: {
 *		compatible = "thermal-sensor-test";
 *		#thermal-sensor-cells = <1>;
 *	};
 *
 *	thermal-zones {
 *		GPU_THERMAL_ZONE_0: {
 *			polling-delay = <1000>;
 *			polling-delay-passive = <100>;
 *			thermal-sensors = <&test_thermal_sensor 0>;
 *
 *			trips {
 *				GPU_THERMAL_ZONE_TRIP_0: {
 *					temperature = <55000>; // milli-degree in Celsius
 *					hysteresis = <1000>;
 *					type = "passive";
 *				};
 *			};
 *
 *			cooling-maps {
 *				GPU_THERMAL_ZONE_MAP_0: {
 *					cooling-device = <&gov 0 2>; // gov device + min/max state
 *					trip = <&trip0>;
 *				};
 *			};
 *		};
 *	};
 */

static u32 thermal_sensor_cells = cpu_to_be32(0x1);
static phandle thermal_zones_phandle[] = { U32_MAX - OF_DEVICE_THERMAL_ZONES };
static phandle thermal_sensor_phandle[] = { THERMAL_SENSOR_PHANDLE_VALUE };
static phandle thermal_zone_trip_0_phandle[] = { U32_MAX - OF_DEVICE_THERMAL_ZONE_TRIP_0 };

/* clang-format off */
struct panthor_governor_fixture_of panthor_governor_of_thermal_sensor = {
	.node = NULL,
	.node_name = TEST_THERMAL_SENSOR_NAME,
	.compatibles = {TEST_THERMAL_SENSOR_COMPATIBLE},
	.num_compatibles = 1,
	.properties = {
		{
			.name = "#thermal-sensor-cells",
			.value = &thermal_sensor_cells,
			.length = sizeof(thermal_sensor_cells),
		},
		{
			.name = "phandle",
			.value = thermal_sensor_phandle,
			.length = sizeof(thermal_sensor_phandle),
		},
	},
};
/* clang-format on */

static u64 polling_delay = cpu_to_be64(1000);
static u64 polling_delay_passive = cpu_to_be64(100);

static u64 temperature = cpu_to_be64(55000);
static u64 hysteresis = cpu_to_be64(1000);

static u32 cooling_device[] = { GOVERNOR_PHANDLE_VALUE, cpu_to_be32(0x0), cpu_to_be32(0x2) };
static u32 thermal_sensor_device[] = { THERMAL_SENSOR_PHANDLE_VALUE, cpu_to_be32(0x0) };

struct panthor_governor_fixture_of gpu_thermal_zone_0 = {
	.node = NULL,
	.node_name = THERMAL_ZONE0_NAME,
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "polling-delay",
			.value = &polling_delay,
			.length = sizeof(polling_delay),
		},
		{
			.name = "polling-delay-passive",
			.value = &polling_delay_passive,
			.length = sizeof(polling_delay_passive),
		},
		{
			.name = "thermal-sensors",
			.value = thermal_sensor_device,
			.length = sizeof(thermal_sensor_device),
		},
		{
			.name = "name",
			.value = THERMAL_ZONE0_NAME,
			.length = sizeof(THERMAL_ZONE0_NAME),
		},
	},
};

struct panthor_governor_fixture_of gpu_thermal_zones = {
	.node = NULL,
	.node_name = "thermal-zones",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "phandle",
			.value = &thermal_zones_phandle,
			.length = sizeof(thermal_zones_phandle),
		},

	},
};

static struct panthor_governor_fixture_of *panthor_governor_of_thermal_zones[] = {
	&gpu_thermal_zone_0,
};

struct panthor_governor_fixture_of gpu_thermal_zone0_trip0 = {
	.node = NULL,
	.node_name = "GPU_THERMAL_ZONE_TRIP_0",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "temperature",
			.value = &temperature,
			.length = sizeof(temperature),
		},
		{
			.name = "hysteresis",
			.value = &hysteresis,
			.length = sizeof(hysteresis),
		},
		{
			.name = "type",
			.value = "passive",
			.length = sizeof("passive"),
		},
		{
			.name = "phandle",
			.value = thermal_zone_trip_0_phandle,
			.length = sizeof(thermal_zone_trip_0_phandle),
		},
	},
};

static struct panthor_governor_fixture_of *panthor_governor_of_thermal_zone0_trips[] = {
	&gpu_thermal_zone0_trip0,
};

struct panthor_governor_fixture_of gpu_thermal_zone_trips = {
	.node = NULL,
	.node_name = "trips",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
	},
};

struct panthor_governor_fixture_of gpu_thermal_zone0_cooling_map0 = {
	.node = NULL,
	.node_name = "GPU_THERMAL_ZONE_MAP_0",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
		{
			.name = "cooling-device",
			.value = &cooling_device,
			.length = sizeof(cooling_device),
		},
		{
			.name = "trip",
			.value = thermal_zone_trip_0_phandle,
			.length = sizeof(thermal_zone_trip_0_phandle),
		},
	},
};

static struct panthor_governor_fixture_of *panthor_governor_of_thermal_zone0_cooling_maps[] = {
	&gpu_thermal_zone0_cooling_map0,
};

struct panthor_governor_fixture_of gpu_thermal_zone_cooling_maps = {
	.node = NULL,
	.node_name = "cooling-maps",
	.compatibles = { 0 },
	.num_compatibles = 0,
	.properties = {
	},
};

static int model_entries_to_of_overlay(struct kunit *test,
				       struct model_entry *model_entries, size_t model_len,
				       u32 **entries)
{
	const size_t components = ARRAY_SIZE(simple_model_weights) * model_len;
	size_t i = 0;
	size_t j = 0;
	u32 *comps =
		kunit_kzalloc(test, array_size(sizeof(u32), components), GFP_KERNEL);

	if (!comps)
		return -EINVAL;

	for (i = 0; i < model_len; i++) {
		struct model_entry *entry = &model_entries[i];

		comps[j++] = cpu_to_be32(entry->block);
		comps[j++] = cpu_to_be32(entry->counter);
		comps[j++] = cpu_to_be32((u32)entry->weight);
	}

	*entries = comps;

	return 0;
}

static void set_base_ipa_model(struct panthor_governor_fixture_of *ipa_model)
{
	ipa_model->properties[REF_MODEL_SCALE_IDX] = (struct property){
		.name = "scale",
		.value = &scale,
		.length = sizeof(scale),
	};
	ipa_model->properties[REF_MODEL_REF_VOLT_IDX] = (struct property){
		.name = "reference-voltage",
		.value = &reference_voltage,
		.length = sizeof(reference_voltage),
	};
	ipa_model->properties[REF_MODEL_NR_WEIGHTS_IDX] = (struct property) {
		.name = "#model-weights",
		.value = &num_model_weights,
		.length = sizeof(num_model_weights),
	};
	ipa_model->properties[REF_MODEL_WEIGHTS_IDX] = (struct property) {
		.name = "model-weights",
		.value = simple_model_weights,
		.length = sizeof(simple_model_weights),
	};
}

static void set_base_thermal_zone(struct panthor_governor_devicetree *overlay)
{
	overlay->root_devs.thermal_sensor = &panthor_governor_of_thermal_sensor;

	overlay->root_devs.thermal_zones = &gpu_thermal_zones;
	overlay->dev_nodes.thermal_zones = panthor_governor_of_thermal_zones;
	overlay->dev_nodes.nr_thermal_zones = ARRAY_SIZE(panthor_governor_of_thermal_zones);

	overlay->root_devs.thermal_trips = &gpu_thermal_zone_trips;
	overlay->dev_nodes.thermal_trips = panthor_governor_of_thermal_zone0_trips;
	overlay->dev_nodes.nr_thermal_trips = ARRAY_SIZE(panthor_governor_of_thermal_zone0_trips);
	overlay->dev_nodes.thermal_zone0_trip0 = &gpu_thermal_zone0_trip0;

	overlay->root_devs.thermal_cooling_maps = &gpu_thermal_zone_cooling_maps;
	overlay->dev_nodes.thermal_cooling_maps = panthor_governor_of_thermal_zone0_cooling_maps;
	overlay->dev_nodes.nr_thermal_cooling_maps =
					ARRAY_SIZE(panthor_governor_of_thermal_zone0_cooling_maps);
	overlay->dev_nodes.thermal_zone0_cooling_map0 = &gpu_thermal_zone0_cooling_map0;
}

static void set_base_overlay(struct panthor_governor_devicetree *overlay)
{
	panthor_governor_set_base_overlay(overlay);
	overlay->root_devs.ipa_node = &power_model_toplevel;
	overlay->root_devs.gpu_props = gpu_node_props_with_power_model;
	overlay->root_devs.nr_props = ARRAY_SIZE(gpu_node_props_with_power_model);

	set_base_ipa_model(&ipa_model_base);
	set_base_thermal_zone(overlay);

	overlay->dev_nodes.ipa_model = &ipa_model_base;
}

static inline void register_drivers(struct kunit *test)
{
	panthor_governor_thermal_driver_register(test);
	panthor_governor_platform_driver_register(test);
}

static void helper_validate_governor_probe(struct kunit *test,
					   struct panthor_governor_devicetree *overlay,
					   bool expected_probe,
					   bool thermal_zone_registration)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_device_cfg cfg = {
		.funcs = {
			.governor = &governor_funcs,
		},
	};

	KUNIT_ASSERT_TRUE(test, panthor_governor_dt_init(fixture, overlay, of_root) == 0);
	kunit_add_action_assert(test, panthor_governor_dt_term, fixture);

	if (thermal_zone_registration)
		panthor_governor_thermal_driver_register(test);

	panthor_governor_platform_driver_register(test);

	pdev = fixture->data->pdev_gpu;

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	kunit_add_action_assert(test, panthor_governor_device_term, pdev);

	if (expected_probe) {
		KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);
		kunit_add_action_assert(test, panthor_governor_device_unregister, pdev);

	} else {
		KUNIT_EXPECT_FALSE(test, panthor_governor_device_register(pdev) == 0);
	}
}

static inline void helper_validate_governor_probe_fail(struct kunit *test,
		struct panthor_governor_devicetree *overlay)
{
	helper_validate_governor_probe(test, overlay, false, true);
}

static inline void helper_validate_governor_probe_success(struct kunit *test,
		struct panthor_governor_devicetree *overlay)
{
	helper_validate_governor_probe(test, overlay, true, true);
}

static inline void helper_validate_governor_probe_success_no_thermal_zones(struct kunit *test,
		struct panthor_governor_devicetree *overlay)
{
	helper_validate_governor_probe(test, overlay, true, false);
}

/**
 * test_panthor_governor_power_model_init_no_device_tree - Test the initialization
 * sequence without a devicetree.
 *
 * @test: Kunit test.
 *
 * When no DT entries exist for this configuration, the power model will not have
 * been allocated, and we double check that this is not reachable.
 */
void test_panthor_governor_power_model_init_no_device_tree(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev = fixture->data->pdev_gpu;
	struct panthor_governor_device *mdev;
	struct device *dev;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_device_cfg cfg = {
		.funcs = {
			.governor = &governor_funcs,
		},
	};

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	kunit_add_action_assert(test, panthor_governor_device_term, pdev);

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);
	kunit_add_action_assert(test, panthor_governor_device_unregister, pdev);

	mdev = platform_get_drvdata(pdev);
	dev = mdev->dev;

	/* At this point, the device registration should have succeeded, but the power models
	 * should not be registered.
	 */
	KUNIT_EXPECT_NULL(test, panthor_governor_get_devfreq_cooling_power(dev));
}

/**
 * test_panthor_governor_power_model_init_ipa_model - Test the initialization
 * sequence with a devicetree containing only power model initialization data.
 *
 * @test: Kunit test.
 *
 * When only the power model data exists, the power model should achieve a
 * partial registration and only be able to provide dynamic and real power for
 * the devfreq cooling device. Note that the real power will most likely be
 * somewhat inaccurate for low device utilization, as it cannot use the thermal
 * model to get the static power utilization.
 *
 * Note that this test is run without the regular changeset overlay and instead
 * coalesces that setup with the regulator overlay.
 */
void test_panthor_governor_power_model_init_ipa_model(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev;
	struct panthor_governor_device *mdev;
	struct device *dev;
	struct devfreq_cooling_power *dfc;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_device_cfg cfg = {
		.funcs = {
			.governor = &governor_funcs,
		},
	};
	struct panthor_governor_devicetree overlay;

	set_base_overlay(&overlay);

	KUNIT_ASSERT_TRUE(test, panthor_governor_dt_init(fixture, &overlay, of_root) == 0);
	kunit_add_action_assert(test, panthor_governor_dt_term, fixture);

	register_drivers(test);

	pdev = fixture->data->pdev_gpu;

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	kunit_add_action_assert(test, panthor_governor_device_term, pdev);
	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);
	kunit_add_action_assert(test, panthor_governor_device_unregister, pdev);

	mdev = platform_get_drvdata(pdev);
	dev = mdev->dev;

	dfc = panthor_governor_get_devfreq_cooling_power(dev);

	/* At this point, the device registration should have succeeded, but the power models
	 * should not be registered.
	 */
	KUNIT_ASSERT_NOT_NULL(test, dfc);
	KUNIT_EXPECT_NOT_NULL(test, dfc->get_real_power);
}

/*
 * test_panthor_governor_power_model_init_missing_entry - Test that the probe fails if the
 *                                                        ipa-model has missing device tree entries
 *
 * @test: Kunit test.
 *
 * If ipa-model is specified in the device tree, it has to contain all required entries.
 * In this test case, ipa-model is missing #model-weights and model-weights, hence governor
 * probe should fail.
 */
void test_panthor_governor_power_model_init_missing_entry(struct kunit *test)
{
	struct panthor_governor_devicetree overlay;
	struct panthor_governor_fixture_of *ipa_model;

	set_base_overlay(&overlay);
	ipa_model = overlay.dev_nodes.ipa_model;

	ipa_model->properties[REF_MODEL_NR_WEIGHTS_IDX] = (struct property){0};
	ipa_model->properties[REF_MODEL_WEIGHTS_IDX] = (struct property){0};

	helper_validate_governor_probe_fail(test, &overlay);
}

/*
 * test_panthor_governor_power_model_init_missing_regulator - Test that the probe fails if
 *							      ipa-model is specified but regulator
 *							      is missing.
 *
 * @test: Kunit test.
 *
 * If ipa-model is specified in the device tree, it has to contain all required entries and a
 * domain regulator. In this test case, ipa-model is specified, but regulator is missing.
 */
void test_panthor_governor_power_model_init_missing_regulator(struct kunit *test)
{
	struct panthor_governor_devicetree overlay;

	set_base_overlay(&overlay);
	overlay.root_devs.regulator = NULL;

	helper_validate_governor_probe_fail(test, &overlay);
}

/*
 * test_panthor_governor_power_model_init_missing_threshold_cycles - Test that the probe fails if
 *								     ipa-model is specified but
 *								     'threshold-cycles' is missing.
 *
 * @test: Kunit test.
 *
 * If ipa-model is specified in the device tree, it has to contain all required entries and
 * 'threshold-cycles' entry in the power-model device tree node needs to be specified as well.
 * In this test case, ipa-model is specified, but 'threshold-cycles' is missing.
 */
void test_panthor_governor_power_model_init_missing_threshold_cycles(struct kunit *test)
{
	struct panthor_governor_devicetree overlay;

	set_base_overlay(&overlay);
	overlay.root_devs.ipa_node = &power_model_incomplete;

	helper_validate_governor_probe_fail(test, &overlay);
}

/*
 * test_panthor_governor_power_model_init_missing_thermal_zones - Test that the ipa_model is skipped
 *								  and governor probe succeeds if the
 *								  devicetree is missing the
 *								  definition of thermal zones.
 * @test: Kunit test.
 *
 * When an associated thermal zone is not defined in the device tree, ipa_model init should be
 * skipped and governor should probe successfully.
 */
void test_panthor_governor_power_model_init_missing_thermal_zones(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct panthor_governor_devicetree overlay;
	struct panthor_governor_device *mdev;

	set_base_overlay(&overlay);

	overlay.root_devs.thermal_sensor = NULL;

	overlay.root_devs.thermal_zones = NULL;
	overlay.dev_nodes.thermal_zones = NULL;
	overlay.dev_nodes.nr_thermal_zones = 0;

	overlay.root_devs.thermal_trips = NULL;
	overlay.dev_nodes.thermal_trips = NULL;
	overlay.dev_nodes.nr_thermal_trips = 0;
	overlay.dev_nodes.thermal_zone0_trip0 = NULL;

	overlay.root_devs.thermal_cooling_maps = NULL;
	overlay.dev_nodes.thermal_cooling_maps = NULL;
	overlay.dev_nodes.nr_thermal_cooling_maps = 0;
	overlay.dev_nodes.thermal_zone0_cooling_map0 = NULL;

	helper_validate_governor_probe_success_no_thermal_zones(test, &overlay);

	/* At this point, governor should probe successfully and IPA model should not be
	 * initialized.
	 */
	mdev = platform_get_drvdata(fixture->data->pdev_gpu);
	KUNIT_EXPECT_NULL(test, panthor_governor_get_devfreq_cooling_power(mdev->dev));
}

static struct model_entry gpu_active_model_weights[] = {
	{ IPA_BLOCK_TYPE_CSHW, GOV_IPA_CONTROL_GPU_ACTIVE_IDX, 1 },
	{ IPA_BLOCK_TYPE_CSHW, 124, 1 },    { IPA_BLOCK_TYPE_CSHW, 125, 2 },
	{ IPA_BLOCK_TYPE_CSHW, 126, 3 },    { IPA_BLOCK_TYPE_CSHW, 127, 4 },
};

/*
 * test_panthor_governor_power_model_init_with_gpu_active - Test that the probe succeeds if the
 *                                                           devicetree has GPU_ACTIVE counter
 *
 * @test: Kunit test.
 *
 * Even though the GPU_ACTIVE counter is enabled by IPA control and power model initialization
 * must success with model weight of GPU_ACTIVE counter.
 */
void test_panthor_governor_power_model_init_with_gpu_active(struct kunit *test)
{
	struct panthor_governor_devicetree overlay;
	struct panthor_governor_fixture_of *ipa_model;

	u32 *model_entries;
	size_t model_size = ARRAY_SIZE(gpu_active_model_weights);
	size_t model_size_be = cpu_to_be32(model_size);

	set_base_overlay(&overlay);
	ipa_model = overlay.dev_nodes.ipa_model;

	KUNIT_ASSERT_TRUE(test, model_entries_to_of_overlay(test,
							    gpu_active_model_weights,
							    model_size,
							    &model_entries) == 0);

	ipa_model->properties[REF_MODEL_NR_WEIGHTS_IDX] = (struct property){
		.name = "#model-weights",
		.value = &model_size_be,
		.length = sizeof(u32),
	};
	ipa_model->properties[REF_MODEL_WEIGHTS_IDX] = (struct property){
		.name = "model-weights",
		.value = model_entries,
		.length = array3_size(model_size, ARRAY_SIZE(simple_model_weights), sizeof(u32)),
	};

	helper_validate_governor_probe_success(test, &overlay);
}

static struct model_entry excess_model_weights[] = {
	{ IPA_BLOCK_TYPE_SHADER, 124, 25 }, { IPA_BLOCK_TYPE_SHADER, 125, 26 },
	{ IPA_BLOCK_TYPE_SHADER, 126, 27 }, { IPA_BLOCK_TYPE_SHADER, 127, 28 },
	{ IPA_BLOCK_TYPE_SHADER, 128, 29 }, { IPA_BLOCK_TYPE_SHADER, 129, 30 },
	{ IPA_BLOCK_TYPE_SHADER, 130, 31 }, { IPA_BLOCK_TYPE_SHADER, 131, 32 },
	{ IPA_BLOCK_TYPE_SHADER, 132, 33 },
};

/*
 * test_panthor_governor_power_model_init_excess_ipa_counters - Test that the probe fails if the
 *                                                               devicetree is misconfigured with
 *                                                               more than 8 counters for a block
 *
 * @test: Kunit test.
 *
 * The hardware supports 5 IPA counter blocks and up to 8 counters for a block requested
 * at any given point. It is a configuration error to request more than 8 counters for a block.
 * More than 40 counters means that more than 8 counters is requested for at least one block.
 * The power model initialization thus fails in such cases.
 */
void test_panthor_governor_power_model_init_excess_ipa_counters(struct kunit *test)
{
	struct panthor_governor_devicetree overlay;
	struct panthor_governor_fixture_of *ipa_model;
	u32 *model_entries;
	size_t model_size = ARRAY_SIZE(excess_model_weights);
	size_t model_size_be = cpu_to_be32(model_size);

	set_base_overlay(&overlay);
	ipa_model = overlay.dev_nodes.ipa_model;

	KUNIT_ASSERT_TRUE(test, model_entries_to_of_overlay(test,
							    excess_model_weights,
							    model_size,
							    &model_entries) == 0);

	ipa_model->properties[REF_MODEL_NR_WEIGHTS_IDX] = (struct property){
		.name = "#model-weights",
		.value = &model_size_be,
		.length = sizeof(u32),
	};
	ipa_model->properties[REF_MODEL_WEIGHTS_IDX] = (struct property){
		.name = "model-weights",
		.value = model_entries,
		.length = array3_size(model_size, ARRAY_SIZE(simple_model_weights), sizeof(u32)),
	};

	helper_validate_governor_probe_fail(test, &overlay);
}

static struct model_entry duplicate_model_weights[] = {
	{ IPA_BLOCK_TYPE_CSHW, 100, 10 },
	{ IPA_BLOCK_TYPE_CSHW, 100, -10 },
};

/*
 * test_panthor_governor_power_model_init_duplicate_ipa_counters - Test that the probe fails if the
 *                                                                  devicetree is misconfigured with
 *                                                                  a duplicate of the same counter.
 * @test: Kunit test.
 *
 * While it's possible to support duplicate counter requests in software, it does
 * not make sense to do so, as the weights are additive.
 */
void test_panthor_governor_power_model_init_duplicate_ipa_counters(struct kunit *test)
{
	struct panthor_governor_devicetree overlay;
	struct panthor_governor_fixture_of *ipa_model;
	u32 *model_entries;
	size_t model_size = ARRAY_SIZE(duplicate_model_weights);
	size_t model_size_be = cpu_to_be32(model_size);

	set_base_overlay(&overlay);
	ipa_model = overlay.dev_nodes.ipa_model;

	KUNIT_ASSERT_TRUE(test, model_entries_to_of_overlay(test,
							    duplicate_model_weights,
							    model_size,
							    &model_entries) == 0);

	ipa_model->properties[REF_MODEL_NR_WEIGHTS_IDX] = (struct property){
		.name = "#model-weights",
		.value = &model_size_be,
		.length = sizeof(u32),
	};
	ipa_model->properties[REF_MODEL_WEIGHTS_IDX] = (struct property){
		.name = "model-weights",
		.value = model_entries,
		.length = array3_size(model_size, ARRAY_SIZE(simple_model_weights), sizeof(u32)),
	};

	helper_validate_governor_probe_fail(test, &overlay);
}

/*
 * At 82 mV, operating at a constant clock rate, the following is a reference output
 * of the thermal model, mapping the temperature of the thermal zone (in mC) to
 * the output of the model (in mW) for static power and for real power estimated
 * by the thermal model.
 *
 * Note that the thermal model always estimates a constant output for the
 * dynamic power usage.
 *
 */
/* clang-format off */
struct temperature_power_curve {
	int millicelsius;
	unsigned long static_milliwatts;
	unsigned long real_milliwatts;
} temp_power_table[] = {
	{ 10000,  53, 90 },
	{ 11000,  56, 93 },
	{ 12000,  59, 96 },
	{ 13000,  62, 99 },
	{ 14000,  66, 103 },
	{ 15000,  69, 106 },
	{ 16000,  73, 110 },
	{ 17000,  77, 114 },
	{ 18000,  81, 118 },
	{ 19000,  86, 123 },
	{ 20000,  90, 127 },
	{ 21000,  95, 132 },
	{ 22000, 101, 138 },
	{ 23000, 106, 143 },
	{ 24000, 112, 149 },
	{ 25000, 118, 155 },
	{ 26000, 125, 162 },
	{ 27000, 132, 169 },
	{ 28000, 139, 176 },
	{ 29000, 147, 184 },
};
/* clang-format on */

/**
 * define REFERENCE_OUTPUT_MW - The expected dynamic power consumption given
 *                              a scaling factor of 100, with a single regulator
 *                              at 820 mV and a 10MHz clock, using the reference
 *                              weights provided below.
 *
 * Note that this is using a separate reference model to calculate the results,
 * and any changes to this model will require a recalculation of this value.
 */
#define REFERENCE_OUTPUT_MW (12)

static struct model_entry dummy_model[] = {
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_EXEC_ISSUE_SLOT_ANY, 299674 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_EXEC_STARVE_ARITH, 26817 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_TEX_CFCH_NUM_L1_CT_OPERATIONS, 226797 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_EXEC_INSTR_SLOT1, -1185776 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_TEX_TFCH_CLK_STALLED, -147729 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_EXEC_INSTR_FMA, 61968 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_RT_RAYS_STARTED, -149038 },
	{ IPA_BLOCK_TYPE_TILER, GOV_IPA_CONTROL_TILER_PRIMASSY_POS_SHADER_WAIT, 93883 },
	{ IPA_BLOCK_TYPE_TILER, GOV_IPA_CONTROL_TILER_IDVS_POS_SHAD_STALL, -69197 },
	{ IPA_BLOCK_TYPE_MEMSYS, GOV_IPA_CONTROL_MEMSYS_L2_RD_MSG_OUT, 176502 },
	{ IPA_BLOCK_TYPE_MEMSYS, GOV_IPA_CONTROL_MEMSYS_L2_EXT_WRITE_NOSNP_FULL, 510351 },
	{ IPA_BLOCK_TYPE_MEMSYS, GOV_IPA_CONTROL_MEMSYS_L2_EXT_WRITE, -402377 },
	{ IPA_BLOCK_TYPE_MEMSYS, GOV_IPA_CONTROL_MEMSYS_L2_RD_MSG_IN_STALL, -66545 },
};

/**
 * helper_validate_select_register_mapping - Validate that the SELECT_n registers
 *                                           have had the correct model values
 *                                           written.
 *
 * @test: Kunit test.
 * @data: Active fixture data.
 * @model_entries: Model being used for testing.
 * @model_len: Number of model entries.
 *
 * Return: 0 on success, otherwise an error code.
 *
 * Validate that the requested counters are correctly programmed onto the
 * interface.
 */
static int helper_validate_select_register_mapping(struct kunit *test,
						   struct panthor_governor_fixture_data *data,
						   struct model_entry *model_entries,
						   size_t model_len)
{
	size_t i = 0;
	size_t count = 0;

	for (i = 0; i < model_len; i++) {
		struct model_entry *entry = &model_entries[i];
		enum ipa_block_type block = entry->block;
		u8 counter = entry->counter;

		DECLARE_BITMAP(selects, BITS_PER_TYPE(u64));
		u64 curr_block = gpu_readq(data->reg + GOV_IPA_CONTROL +
					    GOV_IPA_SELECT_BLOCK_OFFSET(block));
		unsigned long clump;
		unsigned int idx = 0;
		bool found = false;

		bitmap_from_u64(selects, curr_block);

		for_each_set_clump8(idx, clump, selects, BITS_PER_TYPE(u64)) {
			if (clump == counter) {
				count++;
				found = true;
				break;
			}
		}

		if (!found)
			goto exit_error;
	}

	if (count != model_len)
		goto exit_error;

	return 0;
exit_error:
	KUNIT_EXPECT_TRUE_MSG(test, false,
			      "Model entry %zu was not found in SELECT_n register!", i);

	return -EINVAL;
}

struct counter_value {
	enum ipa_block_type block;
	u8 offset;
	u64 value;
} counter_values[] = {
	{ IPA_BLOCK_TYPE_CSHW, GOV_IPA_CONTROL_GPU_ACTIVE_IDX, 49500036 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_EXEC_ISSUE_SLOT_ANY, 0 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_EXEC_STARVE_ARITH, 0 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_TEX_CFCH_NUM_L1_CT_OPERATIONS, 0 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_EXEC_INSTR_SLOT1, 0 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_TEX_TFCH_CLK_STALLED, 0 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_EXEC_INSTR_FMA, 1301544 },
	{ IPA_BLOCK_TYPE_SHADER, GOV_IPA_CONTROL_SC_RT_RAYS_STARTED, 0 },
	{ IPA_BLOCK_TYPE_TILER, GOV_IPA_CONTROL_TILER_PRIMASSY_POS_SHADER_WAIT, 0 },
	{ IPA_BLOCK_TYPE_TILER, GOV_IPA_CONTROL_TILER_IDVS_POS_SHAD_STALL, 4520610 },
	{ IPA_BLOCK_TYPE_MEMSYS, GOV_IPA_CONTROL_MEMSYS_L2_RD_MSG_OUT, 1239588 },
	{ IPA_BLOCK_TYPE_MEMSYS, GOV_IPA_CONTROL_MEMSYS_L2_EXT_WRITE_NOSNP_FULL, 650772 },
	{ IPA_BLOCK_TYPE_MEMSYS, GOV_IPA_CONTROL_MEMSYS_L2_EXT_WRITE, 0 },
	{ IPA_BLOCK_TYPE_MEMSYS, GOV_IPA_CONTROL_MEMSYS_L2_RD_MSG_IN_STALL, 0 },
};

/**
 * helper_write_register_values - Write register values to the correct position in the VALUE_n
 *                                register segment according to the SELECT_n registers.
 * @data: Data for the current active fixture.
 * @counter_values: Counter values including the counter block, offset and value to be written
 * @len: Size of the @counter_values array
 * @write_len: The number of registers to write the value to.
 *
 * This helper writes the counter values to the corresponding register, based on the prior
 * programming of the SELECT_n registers. Only the first @write_len registers have the
 * specified value written to them, the rest will be explicitly zeroed.
 *
 */
static void helper_write_register_values(struct panthor_governor_fixture_data *data,
					 struct counter_value *counter_values, size_t len,
					 size_t write_len)
{
	size_t i = 0;

	for (i = 0; i < len; i++) {
		DECLARE_BITMAP(selects, BITS_PER_TYPE(u64));
		struct counter_value *ctr = &counter_values[i];
		enum ipa_block_type block = ctr->block;
		u8 counter = ctr->offset;
		u64 curr_block = gpu_readq(data->reg + GOV_IPA_CONTROL +
					    GOV_IPA_SELECT_BLOCK_OFFSET(block));
		unsigned long clump;
		unsigned int idx = 0;

		bitmap_from_u64(selects, curr_block);

		for_each_set_clump8(idx, clump, selects, BITS_PER_TYPE(u64)) {
			if (clump == counter) {
				const u64 offset = div_u64(idx, 8);

				gpu_writeq(i < write_len ? ctr->value : 0,
					    data->reg + GOV_IPA_CONTROL +
						    GOV_IPA_VALUE_OFFSET(block, offset));
			}
		}
	}
}

/*
 * test_panthor_governor_power_model_ipa_model_output - Test that the output of the
 *                                                       IPA model produces the right
 *                                                       reference values when given
 *                                                       certain counter values.
 *
 * @test: Kunit test.
 *
 * For this test, we test several different configurations of values in order to check
 * that the counter values are being propagated and have the correct weights applied to them.
 * For reference, we are using a recent power model for the counter configurations and changing
 * the counter values that are being propagated. In particular, we want to see that the
 * contributions of the individual counters are as expected.
 */
void test_panthor_governor_power_model_ipa_model_output(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_device_cfg cfg = {
		.funcs = {
			.governor = &governor_funcs,
		},
	};
	struct panthor_governor_fixture_data *data;
	struct panthor_governor_devicetree overlay;
	struct panthor_governor_fixture_of *reference_ipa_model;
	struct devfreq *dfdev;
	struct panthor_governor_device *mdev;
	struct device *dev;
	struct devfreq_cooling_power *dfc;
	u32 *model_entries;
	const size_t model_size = ARRAY_SIZE(dummy_model);
	size_t model_size_be = cpu_to_be32((u32)model_size);
	u32 power = 0;
	unsigned long clk_rate;

	set_base_overlay(&overlay);
	reference_ipa_model = overlay.dev_nodes.ipa_model;

	KUNIT_ASSERT_TRUE(test, model_entries_to_of_overlay(test,
							    dummy_model,
							    model_size,
							    &model_entries) == 0);

	reference_ipa_model->properties[REF_MODEL_SCALE_IDX] = (struct property){
		.name = "scale",
		.value = &upscale,
		.length = sizeof(upscale),
	};
	reference_ipa_model->properties[REF_MODEL_REF_VOLT_IDX] = (struct property){
		.name = "reference-voltage",
		.value = &reference_voltage,
		.length = sizeof(reference_voltage),
	};
	reference_ipa_model->properties[REF_MODEL_NR_WEIGHTS_IDX] = (struct property){
		.name = "#model-weights",
		.value = &model_size_be,
		.length = sizeof(u32),
	};
	reference_ipa_model->properties[REF_MODEL_WEIGHTS_IDX] = (struct property){
		.name = "model-weights",
		.value = model_entries,
		.length = array3_size(model_size, ARRAY_SIZE(simple_model_weights), sizeof(u32)),
	};

	KUNIT_ASSERT_TRUE(test, panthor_governor_dt_init(fixture, &overlay, of_root) == 0);
	kunit_add_action_assert(test, panthor_governor_dt_term, fixture);

	register_drivers(test);

	data = panthor_governor_get_active_fixture_data();
	pdev = fixture->data->pdev_gpu;

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	kunit_add_action_assert(test, panthor_governor_device_term, pdev);

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);
	kunit_add_action_assert(test, panthor_governor_device_unregister, pdev);

	mdev = platform_get_drvdata(pdev);
	dev = mdev->dev;
	clk_rate = clk_get_rate(mdev->clk);

	KUNIT_EXPECT_TRUE(test,
			  helper_validate_select_register_mapping(test, data, dummy_model,
								  ARRAY_SIZE(dummy_model)) == 0);

	dfdev = devfreq_get_devfreq_by_node(dev->of_node);

	KUNIT_ASSERT_NOT_NULL(test, dfdev);

	dfc = panthor_governor_get_devfreq_cooling_power(dev);

	/* At this point, the device registration should have succeeded, and the power models
	 * should be registered and partially available.
	 */
	KUNIT_ASSERT_NOT_NULL(test, dfc);
	KUNIT_ASSERT_NOT_NULL(test, dfc->get_real_power);

	/* Ensure that we are not running into any race conditions with the devfreq
	 * thread that would change utilization and skew our calculations, which
	 * were calculated to have a fixed utilization ratio of 1.0.
	 */
	devfreq_suspend_device(dfdev);
	pm_runtime_get_sync(dev);

	dfdev->last_status.busy_time = PANTHOR_GOVERNOR_POLLING_MS_DEFAULT * NSEC_PER_MSEC;
	dfdev->last_status.total_time = PANTHOR_GOVERNOR_POLLING_MS_DEFAULT * NSEC_PER_MSEC;

	helper_write_register_values(data, counter_values, ARRAY_SIZE(counter_values),
				     ARRAY_SIZE(counter_values));

	KUNIT_EXPECT_TRUE(test,
			  dfc->get_real_power(dfdev, &power, clk_rate,
					      FIXED_REGULATOR_MILLIVOLTS) == 0);
	KUNIT_EXPECT_EQ(test, power, REFERENCE_OUTPUT_MW);

	pm_runtime_put(dev);
	devfreq_resume_device(dfdev);
}

static int ipa_get_real_power_exit_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct panthor_governor_fixture_data *data =
		panthor_governor_get_active_fixture_data();

	if (IS_ERR_OR_NULL(data)) {
		pr_err("Executing exit handler outside of test context");
		return KPROBE_SKIP_EXIT_HANDLER;
	}

	/* Check that get_real_power hasn't returned an error. */
	KUNIT_EXPECT_TRUE(data->test, (int)regs_return_value(regs) == 0);
	complete(&data->test_completion);

	return 0;
}

/*
 * test_panthor_governor_power_model_cooling_device - Test that the cooling device was
 *						      correctly registered and that
 *						      the get_real_power callback is used
 *						      by the Energy Model framework.
 *
 * @test: Kunit test.
 */
void test_panthor_governor_power_model_cooling_device(struct kunit *test)
{
	struct panthor_governor_fixture *fixture = test->priv;
	struct platform_device *pdev;
	struct panthor_governor_device_funcs governor_funcs = {
		.ioremap_init = &helper_ioremap_init,
		.ioremap_term = &helper_ioremap_term,
	};
	struct panthor_governor_device_cfg cfg = {
		.funcs = {
			.governor = &governor_funcs,
		},
	};
	struct panthor_governor_fixture_data *data;
	struct panthor_governor_devicetree overlay;
	struct panthor_governor_device *mdev;
	struct thermal_cooling_device *cooling_dev;
	struct device *dev;
	u32 power;
	struct kretprobe get_real_power_kprobe = {
		.kp.symbol_name = "panthor_governor_ipa_power_get_real",
		.handler = ipa_get_real_power_exit_handler,
	};
	int err;

	set_base_overlay(&overlay);

	KUNIT_ASSERT_TRUE(test, panthor_governor_dt_init(fixture, &overlay, of_root) == 0);
	kunit_add_action_assert(test, panthor_governor_dt_term, fixture);

	register_drivers(test);

	data = panthor_governor_get_active_fixture_data();
	pdev = fixture->data->pdev_gpu;

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_init(pdev, &cfg) == 0);
	kunit_add_action_assert(test, panthor_governor_device_term, pdev);

	KUNIT_ASSERT_TRUE(test, panthor_governor_device_register(pdev) == 0);
	kunit_add_action_assert(test, panthor_governor_device_unregister, pdev);

	mdev = platform_get_drvdata(pdev);
	dev = mdev->dev;

	/* Check that the cooling device has been correctly registered. */
	cooling_dev = panthor_governor_get_thermal_cooling_device(dev);
	KUNIT_ASSERT_NOT_NULL(test, cooling_dev->ops);
	KUNIT_ASSERT_NOT_NULL(test, cooling_dev->ops->get_requested_power);

	init_completion(&data->test_completion);
	err = register_kretprobe(&get_real_power_kprobe);
	KUNIT_ASSERT_TRUE_MSG(
		test, err == 0, "Could not register get_real_power kprobe (err:%d)", err);

	pm_runtime_get(mdev->dev);

	/* get_requested_power() should use get_real_power() callback if the registration for
	 * Energy Model was correct.
	 */
	cooling_dev->ops->get_requested_power(cooling_dev, &power);

	KUNIT_EXPECT_NE_MSG(
		test,
		wait_for_completion_timeout(&data->test_completion,
					    TIMEOUT_GET_REAL_POWER_JIFFIES),
		0,
		"Timed out waiting for get_real_power kprobe!");

	pm_runtime_put(mdev->dev);

	unregister_kretprobe(&get_real_power_kprobe);
}
