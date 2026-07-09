/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_H_
#define _PANTHOR_GOVERNOR_H_

#include <linux/devfreq.h>

#define PANTHOR_GOVERNOR_POLLING_MS_MIN (10)
#define PANTHOR_GOVERNOR_POLLING_MS_MAX (1000)

#ifdef CONFIG_DRM_PANTHOR_DVFS_POLLING_MS
#define PANTHOR_GOVERNOR_POLLING_MS_DEFAULT CONFIG_DRM_PANTHOR_DVFS_POLLING_MS
#else
#define PANTHOR_GOVERNOR_POLLING_MS_DEFAULT 100
#endif

struct panthor_governor_ipa_client;
struct panthor_governor_core_mask_client;
struct platform_device;

/**
 * struct panthor_governor_device_funcs - Panthor Governor device GPU-instance specific
 *                                         operaional functions for managing ioremaps.
 *
 * @ioremap_init: A instance's specific ioremap initialization for operations.
 * @ioremap_term: A instance's specific ioremap termination for shutdown.
 */
struct panthor_governor_device_funcs {
	int (*ioremap_init)(struct platform_device *pdev);
	void (*ioremap_term)(struct platform_device *pdev);
};

/**
 * enum utilization_mode - Utilization calculation mode for multiple-partition GPU
 *
 * Utilization for DevFreq can be calculated differently depending on this mode
 * if GPU has multiple partitions. This can be selected via module param, utilization_mode.
 */
enum utilization_mode {
	/** @SUMUP: Sum up busy_times of all partitions. */
	SUMUP,
	/** @BUSIEST: Pick up the longest busy_time from all partitions. */
	BUSIEST,
	/** @AVERAGE: Average busy_times of all partitions. */
	AVERAGE,
};

/**
 * struct panthor_governor_device - Panthor Governor device
 *
 * @dev: Pointer to Generic Linux device.
 * @ipa: IPA clients per partition.
 * @status: Temporary DevFreq status per partition.
 * @core_mask: Core Mask client.
 * @devfreq_profile: Linux DevFreq Device profile.
 * @devfreq: Pointer to a DevFreq instance.
 * @regulator_data: Private structure used to store information about the
 *                  current level regulator.
 * @regulator_data.regulator: Pointer to a regulator in the current level
 *                            of the clock/voltage domain hierarchy if present.
 *                            NULL otherwise.
 * @regulator_data.name: Name used to retrieve regulator.
 * @regulator_data.token: Token used when releasing the regulator.
 * @clk: Pointer to clock instance.
 * @funcs: GPU Governor device functions.
 * @devfreq_lockdep_key: Lockdep key for devfreq lock.
 * @nr_regs: The number of GPU governor pages.
 * @gov_reg: Array of register mappings used to access the GPU governor pages.
 * @current_frequency: Current GPU clock frequency in Hz as per opp-hz.
 * @current_voltage: Current top level GPU regulator voltage in uV.
 * @utilization: Private structure used to store information about the GPU
 *               utilization times.
 * @utilization.busy_time: Duration of time the client device was in busy state.
 * @utilization.idle_time: Duration of time the client device was in idle state.
 * @utilization.total_time: Accumulation of idle and busy time.
 */
struct panthor_governor_device {
	struct device *dev;
	struct panthor_governor_core_mask_client *core_mask;
	struct panthor_governor_ipa_client **ipa;
	struct devfreq_dev_status *status;
	/** @utilization_mode: Utilization mode. */
	enum utilization_mode utilization_mode;
	struct devfreq_dev_profile devfreq_profile;
	struct devfreq *devfreq;
	struct regulator_data {
		struct regulator *regulator;
		const char *name;
		int token;
	} regulator_data;

	struct clk *clk;
	struct panthor_governor_device_funcs funcs;
	struct lock_class_key devfreq_lockdep_key;

	int nr_regs;
	void __iomem **gov_reg;

	unsigned long current_frequency;
	unsigned long current_voltage;

	struct utilization {
		ktime_t busy_time;
		ktime_t idle_time;
		ktime_t total_time;
	} utilization;
};

struct panthor_governor_device_cfg {
	struct devfreq_dev_profile *devfreq_profile;
	struct funcs {
		struct panthor_governor_core_mask_client_funcs *core_mask;
		struct panthor_governor_ipa_client_funcs *ipa;
		struct panthor_governor_device_funcs *governor;
	} funcs;
};

#if IS_ENABLED(CONFIG_DRM_PANTHOR_GOVERNOR_TEST)
/**
 * panthor_governor_get_pdev_count() - Get the number of registered Governor platform devices.
 *
 * Return: the total number of GPU governor platform device drivers, greater or equal to zero.
 *         A negative value suggests bug in the implementation.
 */
int __must_check panthor_governor_get_pdev_count(void);

int panthor_governor_test_device_status(struct device *dev, struct devfreq_dev_status *status);
int panthor_governor_test_device_target(struct device *dev, unsigned long *freq);
#endif

/**
 * panthor_governor_device_unregister() - Unregister the device, readying the next step call of
 *                                         terminating the ownership on operational flow.
 *
 * @pdev: Pointer to the platform-device.
 */
void panthor_governor_device_unregister(struct platform_device *pdev);

/**
 * panthor_governor_device_register() - Register the given platform-device and
 *                                       the Governor operational flow.
 *
 * @pdev: Pointer to the platform-device.
 *
 * Return: 0 on success, otherwise an error code.
 *
 * The registration steps are strictly ordered in the following sequence:
 * 1. Register the OPP table and get the initial OPP entry which is required by step 2.
 * 2. Register IPA client
 * 3. Register DevFreq and cooling device
 * 4. Register Core mask client.
 *    This is done last to prevent invalid accesses to cur_core_mask read-only sysfs entry.
 */
int __must_check panthor_governor_device_register(struct platform_device *pdev);

/**
 * panthor_governor_device_init() - Initialize the given platform-device for further preparatory
 *                                   steps to enable the Panthor Governor operational flow. The
 *                                   device is assigned as operational owner on success.
 *
 * @pdev: Pointer to the platform-device.
 * @cfg:  Pointer to the configuration parameters.
 *
 * Return: 0 on success, otherwise an error code.
 */
int __must_check panthor_governor_device_init(struct platform_device *pdev,
					       struct panthor_governor_device_cfg *cfg);

/**
 * panthor_governor_device_term() - Terminate the previously initialized operational
 *                                   flow, and the operational ownership released from
 *                                   the given device.
 *
 * @pdev: Pointer to the platform-device that has done a successful call with
 *        panthor_governor_device_init().
 */
void panthor_governor_device_term(struct platform_device *pdev);

/**
 * panthor_governor_prepare() - Callback function for device PM prepare
 *
 * @dev: Pointer to governor device
 *
 * Return: 0 on success, otherwise an error code.
 */
int __must_check panthor_governor_prepare(struct device *dev);

/**
 * panthor_governor_suspend() - Callback function for device PM suspend & runtime_suspend
 *
 * @dev: Pointer to governor device
 *
 * Return: 0 on success, otherwise an error code.
 */
int __must_check panthor_governor_suspend(struct device *dev);

/**
 * panthor_governor_resume() - Callback function for device PM resume & runtime_resume
 *
 * @dev: Pointer to governor device
 *
 * Return: 0 on success, otherwise an error code.
 */
int __must_check panthor_governor_resume(struct device *dev);

#endif /* _PANTHOR_GOVERNOR_H_ */
