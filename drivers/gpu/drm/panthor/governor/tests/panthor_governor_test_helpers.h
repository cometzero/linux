/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_TEST_HELPERS_H_
#define _PANTHOR_GOVERNOR_TEST_HELPERS_H_

#include <linux/errno.h>
#include <linux/kprobes.h>
#include <linux/of.h>
#include <linux/ptrace.h>
#include <kunit/test.h>

struct platform_device;

#define KPROBE_TIMEOUT_MS (30UL * MSEC_PER_SEC)
#define KPROBE_TIMEOUT_JIFFIES (__msecs_to_jiffies(KPROBE_TIMEOUT_MS))
#define KPROBE_SKIP_EXIT_HANDLER (1)

#define TEST_GPU_GOVERNOR_NODE_NAME "test_governor_gpu"

#define kunit_add_action_assert(test, func, arg) \
	KUNIT_ASSERT_EQ(test, 0, kunit_add_action_or_reset(test, func##_wrapper, arg))

struct panthor_governor_fixture_data {
	void __iomem *reg;
	struct platform_device *pdev_gpu;
	struct platform_device *pdev_coregroup;
	struct kunit *test;
	struct completion test_completion;
	void *custom_data;
};

struct panthor_governor_wrapped_fixture_data {
	struct of_changeset cset;
	struct kretprobe ipa_status;
};

struct panthor_governor_fixture {
	struct panthor_governor_fixture_data *data;
	struct panthor_governor_wrapped_fixture_data wrapped_data;
};

#define FIXED_REGULATOR_MICROVOLTS (820000)
#define FIXED_REGULATOR_MILLIVOLTS (FIXED_REGULATOR_MICROVOLTS / 1000)

#define CLOCK_NAME "dummy"
#define CORE_MASK_LOWEST_OPP (0x1)
#define PANTHOR_GOVERNOR_OF_MAX_PROPS 16
#define MAX_COMPATIBLE 2

struct panthor_governor_fixture_of {
	struct device_node *node;
	char *node_name;
	const char *compatibles[MAX_COMPATIBLE];
	size_t num_compatibles;
	struct property properties[PANTHOR_GOVERNOR_OF_MAX_PROPS];
};

struct panthor_governor_devicetree {
	struct {
		struct panthor_governor_fixture_of *core_mask_opp_node;
		struct panthor_governor_fixture_of *opp_node;
		struct panthor_governor_fixture_of *clk;
		struct panthor_governor_fixture_of *regulator;
		struct panthor_governor_fixture_of *ipa_node;
		struct panthor_governor_fixture_of *gpu_node;
		struct panthor_governor_fixture_of *thermal_sensor;
		struct panthor_governor_fixture_of *thermal_zones;
		struct panthor_governor_fixture_of *thermal_trips;
		struct panthor_governor_fixture_of *thermal_cooling_maps;
		struct property **gpu_props;
		size_t nr_props;
	} root_devs;

	struct {
		struct panthor_governor_fixture_of **core_mask_opps;
		size_t nr_core_mask_opps;
		struct panthor_governor_fixture_of **opps;
		size_t nr_opps;
		struct panthor_governor_fixture_of *ipa_model;
		struct panthor_governor_fixture_of **thermal_zones;
		size_t nr_thermal_zones;
		struct panthor_governor_fixture_of **thermal_trips;
		size_t nr_thermal_trips;
		struct panthor_governor_fixture_of **thermal_cooling_maps;
		size_t nr_thermal_cooling_maps;
		struct panthor_governor_fixture_of *thermal_zone0_trip0;
		struct panthor_governor_fixture_of *thermal_zone0_cooling_map0;
	} dev_nodes;

	struct panthor_governor_devicetree *children;
	size_t num_children;
};

int panthor_governor_dt_init(struct panthor_governor_fixture *fixture,
							 struct panthor_governor_devicetree *dt,
							 struct device_node *parent);
void panthor_governor_dt_term(struct panthor_governor_fixture *fixture);

enum panthor_governor_fixture_of_opps {
	OF_OPP_10MHZ_1C_65UV,
	OF_OPP_50MHZ_2C_65UV,
	OF_OPP_100MHZ_1C_82UV,
	OF_OPP_COUNT
};

enum panthor_governor_fixture_of_device {
	OF_DEVICE_OPPS = 1,
	OF_DEVICE_CORE_MASK_OPPS,
	OF_DEVICE_COREGROUP_OPPS,
	OF_DEVICE_CLOCK,
	OF_DEVICE_COREGROUP_CLOCK,
	OF_DEVICE_GPU_REG,
	OF_DEVICE_POWER_MODEL,
	OF_DEVICE_GOVERNOR,
	OF_DEVICE_THERMAL_SENSOR,
	OF_DEVICE_THERMAL_ZONES,
	OF_DEVICE_THERMAL_ZONE_TRIP_0,
	OF_DEVICE_FLEX_CLOCK,
	OF_DEVICE_FLEX_REGULATOR,
	OF_DEVICE_COUNT
};

#define GOVERNOR_PHANDLE_VALUE (U32_MAX - OF_DEVICE_GOVERNOR)
#define THERMAL_SENSOR_PHANDLE_VALUE (U32_MAX - OF_DEVICE_THERMAL_SENSOR)

extern struct property gpu_clk_prop;
extern struct property gpu_regulator_prop;

struct panthor_governor_fixture_data *panthor_governor_get_active_fixture_data(void);

void panthor_governor_set_active_fixture_data(struct panthor_governor_fixture_data *data);

void panthor_governor_platform_driver_register(struct kunit *test);

u64 helper_ms_to_gpu_cycles(u64 time_ms, u64 gpu_freq);

int panthor_governor_of_init(struct panthor_governor_fixture *fixture);
void panthor_governor_of_term(struct panthor_governor_fixture *fixture);
int panthor_governor_of_entries_init(struct of_changeset *cset,
				      struct panthor_governor_fixture_of **of_entries,
				      u64 of_entries_count, struct device_node *parent);

int helper_ioremap_init(struct platform_device *pdev);
void helper_ioremap_term(struct platform_device *pdev);

void panthor_governor_thermal_driver_register(struct kunit *test);
void panthor_governor_clock_flex_driver_register(struct kunit *test);
void panthor_governor_regulator_flex_driver_register(struct kunit *test);


void panthor_governor_set_base_overlay(struct panthor_governor_devicetree *overlay);

#endif /* _PANTHOR_GOVERNOR_TEST_HELPERS_H_ */
