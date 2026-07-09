/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_CORE_MASK_H_
#define _PANTHOR_GOVERNOR_CORE_MASK_H_

#include <linux/mutex.h>
#include <linux/types.h>

struct devfreq_dev_status;
struct dev_pm_opp;
struct panthor_governor_core_mask_client;
struct platform_device;

/**
 * struct panthor_governor_core_mask_client_funcs - Panthor Governor device GPU-instance specific
 *                                                   operational functions for managing core_mask.
 *
 * @update: An instance's specific core-mask update callback for dealing with a new target.
 * @get: An instance's specific core-mask get callback for dealing with a new target.
 */
struct panthor_governor_core_mask_client_funcs {
	int (*update)(struct panthor_governor_core_mask_client *client, u64 target_core_mask);
	u64 (*get)(struct panthor_governor_core_mask_client *client);
};

/**
 * struct panthor_governor_core_mask_client - Panthor Governor device's client for
 *                                             managing core-mask
 *
 * @link: Links for connection lists.
 * @dev: Pointer to Generic Linux device.
 * @core_mask_reg: register mapping used to update the GPU runtime core_mask pattern.
 * @active: true if core mask client is active, false otherwise.
 * @funcs: The core-mask client's specific operational callback functions.
 * @current_core_mask: The lastest active core-mask pattern retained inside the client.
 * @opp_table: Array of core mask opps. Core mask scaling is done at a fixed frequency.
 * @opp_table.freq: frequency at which @opp_table.core_mask should be used.
 * @opp_table.core_masks: Array of core masks to use at @opp_table.freq, based on
 *                        @opp_table.thresholds.
 * @opp_table.thresholds: Array of GPU utilization thresholds used to select
 *                        a core mask from @opp_table.core_masks.
 * @opp_count: Number of core mask opps.
 * @lock: Lock for synchronized data fields access/update.
 */
struct panthor_governor_core_mask_client {
	struct list_head link;
	struct device *dev;
	void __iomem *core_mask_reg;
	bool active;
	struct panthor_governor_core_mask_client_funcs funcs;

	u64 current_core_mask;

	struct core_mask_table {
		u64 freq;
		u64 *core_masks;
		u32 *thresholds;
		int core_masks_count;
	} *opp_table;
	int opp_count;

	struct mutex lock;
};

/**
 * panthor_governor_core_mask_opp_get() - Get core mask and threshold value for
 *                                         a given operating frequency.
 *
 * @client: Pointer to core mask client.
 * @status: DevFreq status stored from the DevFreq target() function.
 *          This structure is used to retrieve the core mask value
 *           associated to a utilization at a fixed frequency.
 * @core_mask: Output core_mask matching with the passed utilisation and frequency.
 * @threshold: Threshold value associated to @core_mask.
 *
 * Return: On success, a core mask threshold associated to the current DevFreq status.
 *         Error code otherwise.
 */
int panthor_governor_core_mask_opp_get(struct panthor_governor_core_mask_client *client,
					struct devfreq_dev_status *status, u64 *core_mask,
					u32 *threshold);

/**
 * panthor_governor_core_mask_register() - Register CORE_MASK client
 *
 * @client: Pointer to core mask client.
 *
 * Return: 0 on success. Error code otherwise.
 */
int panthor_governor_core_mask_register(struct panthor_governor_core_mask_client *client);

/**
 * panthor_governor_core_mask_unregister() - Unregister CORE_MASK client
 *
 * @client: Pointer to core mask client.
 */
void panthor_governor_core_mask_unregister(struct panthor_governor_core_mask_client *client);

/**
 * panthor_governor_core_mask_init() - Initialize CORE_MASK client
 *
 * @pdev: Pointer to the platform device.
 * @idx: Index (starting from 0) of the GPU governor page the client initializes with.
 * @core_mask_funcs: Pointer to the callbacks to configure the client. If NULL,
 *                   the client will assume the internal default is intended.
 *
 * Return: Pointer to core mask client. Error pointer otherwise.
 *
 * Allocation of the resource is handled by the caller.
 */
struct panthor_governor_core_mask_client *
panthor_governor_core_mask_init(struct platform_device *pdev, int idx,
				struct panthor_governor_core_mask_client_funcs *core_mask_funcs);

/**
 * panthor_governor_core_mask_term() - Terminate CORE_MASK client
 *
 * @client: Pointer to core mask client.
 */
void panthor_governor_core_mask_term(struct panthor_governor_core_mask_client *client);

/**
 * panthor_governor_core_mask_resume() - Restore AM_GOV_CORE_MASK register value on resume
 *
 * @client: Pointer to core mask client.
 *
 * This function must be called by RuntimePM resume.
 */
void panthor_governor_core_mask_resume(struct panthor_governor_core_mask_client *client);

/**
 * panthor_governor_core_mask_update() - Write core mask value to register
 *
 * @client: Pointer to core mask client.
 * @target_core_mask: Core mask value to write
 *
 * Return: 0 on success, error code otherwise.
 */
int panthor_governor_core_mask_update(struct panthor_governor_core_mask_client *client,
					     u64 target_core_mask);
#endif /* _PANTHOR_GOVERNOR_CORE_MASK_H_ */
