// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2024 ARM Limited. All rights reserved. */

#include "panthor_governor_device.h"
#include "panthor_governor_hw_access.h"
#include "panthor_governor_ipa.h"
#include "panthor_governor_ipa_control.h"
#include "panthor_governor_ipa_power.h"

#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

int panthor_governor_ipa_register(struct panthor_governor_ipa_client *client,
				   unsigned long current_frequency)
{
	int ret = 0;

	if (ZERO_OR_NULL_PTR(client))
		return -EINVAL;

	if (IS_ERR_OR_NULL(client->dev))
		return -EINVAL;

	if (!client->active)
		return 0;

	if (client->funcs.private_data_init)
		ret = client->funcs.private_data_init(client, current_frequency);

	return ret;
}

void panthor_governor_ipa_unregister(struct panthor_governor_ipa_client *client)
{
	if (IS_ERR_OR_NULL(client))
		return;

	if (IS_ERR_OR_NULL(client->dev))
		return;

	if (!client->active)
		return;

	if (client->funcs.private_data_term)
		client->funcs.private_data_term(client);
}

static int panthor_governor_ipa_private_data_init(struct panthor_governor_ipa_client *client,
						   unsigned long current_frequency)
{
	int err = 0;

	if (IS_ERR_OR_NULL(client))
		return -EINVAL;

	err = panthor_governor_ipa_control_init(client, current_frequency);

	if (err)
		return err;

	err = panthor_governor_ipa_power_model_init(client);
	if (err && err != -EOPNOTSUPP)
		goto term_ipa_control;

	err = panthor_governor_ipa_control_start(client, current_frequency);
	if (err)
		goto term_power_model;

	return 0;

term_power_model:
	panthor_governor_ipa_power_model_term(client);
term_ipa_control:
	panthor_governor_ipa_control_term(client);
	return err;
}

static void panthor_governor_ipa_private_data_term(struct panthor_governor_ipa_client *client)
{
	if (IS_ERR_OR_NULL(client))
		return;

	panthor_governor_ipa_power_model_term(client);
	panthor_governor_ipa_control_term(client);

	client->private_data = NULL;
}

static int __must_check panthor_governor_ipa_get_status(
	struct panthor_governor_ipa_client *client, struct devfreq_dev_status *devfreq_status)
{
	int ret = panthor_governor_ipa_control_utilization(client, devfreq_status);

	/* Accumulate intermittent DevFreq status that may have been calculated due to:
	 * - GPU frequency change
	 * - IPA suspend
	 */
	devfreq_status->total_time += client->accum_devfreq_status.total_time;
	devfreq_status->busy_time += client->accum_devfreq_status.busy_time;

	/* Reset intermediate DevFreq status after consuming it. */
	client->accum_devfreq_status.total_time = 0;
	client->accum_devfreq_status.busy_time = 0;

	return ret;
}

static int panthor_governor_ipa_update(struct panthor_governor_ipa_client *client)
{
	struct panthor_governor_ipa_control *ipa_control;
	struct devfreq_dev_status devfreq_status;
	int err;

	if (IS_ERR_OR_NULL(client))
		return -EINVAL;

	ipa_control = client->private_data;

	if (IS_ERR_OR_NULL(ipa_control))
		return -EINVAL;

	/* Get GPU utilization before a GPU frequency update. */
	err = panthor_governor_ipa_control_utilization(client, &devfreq_status);
	if (err)
		return err;

	client->accum_devfreq_status.total_time += devfreq_status.total_time;
	client->accum_devfreq_status.busy_time += devfreq_status.busy_time;

	return err;
}

static int panthor_governor_ipa_suspend(struct panthor_governor_ipa_client *client)
{
	struct devfreq_dev_status devfreq_status = {};
	int err = panthor_governor_ipa_control_utilization(client, &devfreq_status);

	if (err)
		dev_err(client->dev, "Failed to get IPA control utilization on IPA suspend: %d",
			err);

	/* Accumulate Devfreq status upon a suspend. */
	client->accum_devfreq_status.total_time += devfreq_status.total_time;
	client->accum_devfreq_status.busy_time += devfreq_status.busy_time;

	return panthor_governor_ipa_control_stop(client);
}

static int panthor_governor_ipa_resume(struct panthor_governor_ipa_client *client,
					unsigned long frequency)
{
	return panthor_governor_ipa_control_start(client, frequency);
}

struct panthor_governor_ipa_client *
panthor_governor_ipa_init(struct platform_device *pdev, int idx,
			   struct panthor_governor_ipa_client_funcs *client_funcs)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(&pdev->dev);
	struct panthor_governor_ipa_client *client;
	u64 gov_features;

	client = devm_kzalloc(&pdev->dev, sizeof(*client), GFP_KERNEL);

	if (ZERO_OR_NULL_PTR(client))
		return ERR_PTR(-ENOMEM);

	client->dev = &pdev->dev;

	if (!mdev->gov_reg)
		return client;

	if (WARN_ON(idx >= mdev->nr_regs)) {
		devm_kfree(&pdev->dev, client);
		return ERR_PTR(-EINVAL);
	}

	gov_features = gpu_readq(mdev->gov_reg[idx] + GOV_FEATURES);

	client->active = GOV_FEATURES_HAS_IPA_CONTROL(gov_features);

	dev_info(&pdev->dev, "GOV_FEATURES.IPA_CONTROL=%u", client->active);

	if (!client->active)
		return client;

	if (client_funcs) {
		client->funcs = *client_funcs;
		return client;
	}

	client->reg = (mdev->gov_reg[idx] + GOV_IPA_CONTROL);
	client->funcs.get_status = &panthor_governor_ipa_get_status;
	client->funcs.update = &panthor_governor_ipa_update;
	client->funcs.private_data_init = &panthor_governor_ipa_private_data_init;
	client->funcs.private_data_term = &panthor_governor_ipa_private_data_term;
	client->funcs.suspend = &panthor_governor_ipa_suspend;
	client->funcs.resume = &panthor_governor_ipa_resume;

	return client;
}

void panthor_governor_ipa_term(struct panthor_governor_ipa_client *client)
{
	struct device *dev;

	if (IS_ERR_OR_NULL(client))
		return;

	if (IS_ERR_OR_NULL(client->dev))
		return;

	dev = client->dev;

	devm_kfree(dev, client);
}
