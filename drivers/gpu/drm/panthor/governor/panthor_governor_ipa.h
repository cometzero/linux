/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_IPA_H_
#define _PANTHOR_GOVERNOR_IPA_H_

#include <linux/devfreq.h>
#include <linux/types.h>

struct panthor_governor_ipa_client;
struct platform_device;

/**
 * struct panthor_governor_ipa_client_funcs - Panthor Governor device GPU-instance specific
 *                                             IPA callback functions.
 * @get_status: Callback to get current IPA operation status.
 * @update: Callback to update IPA operation before changing the GPU clock frequency.
 * @private_data_init: Callback to initialize the IPA client private data.
 * @private_data_term: Callback to terminate the IPA client private data.
 * @suspend: Callback to suspend the IPA operation.
 * @resume: Callback to resume the IPA operation.
 */
struct panthor_governor_ipa_client_funcs {
	int (*get_status)(struct panthor_governor_ipa_client *client,
			  struct devfreq_dev_status *status);
	int (*update)(struct panthor_governor_ipa_client *client);
	int (*private_data_init)(struct panthor_governor_ipa_client *client,
				 unsigned long current_frequency);
	void (*private_data_term)(struct panthor_governor_ipa_client *client);
	int (*suspend)(struct panthor_governor_ipa_client *client);
	int (*resume)(struct panthor_governor_ipa_client *client,
		      unsigned long current_frequency);
};

/**
 * struct panthor_governor_ipa_client - Top-level client that exposes
 *                                       utilization and cooling power
 *                                       information based on the IPA
 *                                       IPA power model.
 * @dev: Panthor Governor device.
 * @reg: IPA control register page.
 * @active: true if the current level of clock/voltage in the domain hierarchy
 *          is active, or false otherwise.
 * @funcs: External interface to the IPA client.
 * @accum_devfreq_status: DevFreq status accumulator.
 *                        This structure is used to store temporary utilization
 *			  between two DevFreq status() calls. Intermediate
 *			  utilization needs to be accumulated in following cases:
 *                        - Before the target function updates the GPU clock
 *                          frequency, HW counters need to be queried and
 *                          the GPU utilization calculated.
 *                          Not doing it would result in invalid utilization
 *                          metric. HW counters are incrementing at different
 *                          speed depending on the GPU clock frequency.
 *			  - Before an IPA suspend, to avoid samples loss due to
 *			    counter reset.
 * @private_data: Private data used by the registered IPA client.
 */
struct panthor_governor_ipa_client {
	struct device *dev;
	void __iomem *reg;
	bool active;

	struct panthor_governor_ipa_client_funcs funcs;
	struct devfreq_dev_status accum_devfreq_status;
	void *private_data;
};

/**
 * panthor_governor_ipa_register() - Register an IPA_CONTROL client
 *
 * @client: Pointer to the IPA client.
 * @current_frequency: Current GPU frequency used for sampling utilization.
 *
 * Return: 0 on success. Error code otherwise
 */
int panthor_governor_ipa_register(struct panthor_governor_ipa_client *client,
				   unsigned long current_frequency);

/**
 * panthor_governor_ipa_unregister() - Unregister an IPA_CONTROL client
 *
 * @client: Pointer to the IPA client.
 */
void panthor_governor_ipa_unregister(struct panthor_governor_ipa_client *client);

/**
 * panthor_governor_ipa_init() - Initialize an IPA_CONTROL client
 *
 * @pdev: Pointer to the platform device.
 * @idx: Index (starting from 0) of the GPU governor page the client initializes with.
 * @client_funcs: Pointer to the callbacks to configure the client. If NULL,
 *                the client will assume the internal default is intended.
 *
 * Return: Pointer to the registered IPA client. Error pointer otherwise.
 *
 * Allocation of the resource is handled by the caller.
 */
struct panthor_governor_ipa_client *
panthor_governor_ipa_init(struct platform_device *pdev, int idx,
			  struct panthor_governor_ipa_client_funcs *client_funcs);

/**
 * panthor_governor_ipa_term() - Terminate an IPA_CONTROL client
 *
 * @client: Pointer to the IPA client.
 */
void panthor_governor_ipa_term(struct panthor_governor_ipa_client *client);

#endif /* _PANTHOR_GOVERNOR_IPA_H_ */
