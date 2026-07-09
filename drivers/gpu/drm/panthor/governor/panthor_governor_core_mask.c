// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include "panthor_governor_core_mask.h"
#include "panthor_governor_device.h"
#include "panthor_governor_hw_access.h"
#include "panthor_governor_trace.h"

#include <linux/devfreq.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/version.h>

static LIST_HEAD(sysfs_client_list_head);

static struct panthor_governor_core_mask_client *
panthor_governor_get_sysfs_client(struct device *dev)
{
	struct panthor_governor_core_mask_client *client_entry, *next_client_entry;

	list_for_each_entry_safe(client_entry, next_client_entry, &sysfs_client_list_head, link) {
		struct devfreq *dfdev;

		dfdev = devfreq_get_devfreq_by_node(client_entry->dev->of_node);

		if (WARN_ON(IS_ERR_OR_NULL(dfdev)))
			continue;

		if (&dfdev->dev == dev)
			return client_entry;
	}

	return NULL;
}

static u64 get_core_mask_lowest_opp(struct panthor_governor_core_mask_client *client)
{
	int i, found_opp_id;
	u64 lowest_freq = client->opp_table[0].freq;

	for (i = 1, found_opp_id = 0; i < client->opp_count; i++) {
		if (client->opp_table[i].freq < lowest_freq) {
			found_opp_id = i;
			lowest_freq = client->opp_table[i].freq;
		}
	}

	/* core_masks array is in ascending order by design. */
	return client->opp_table[found_opp_id].core_masks[0];
}

/**
 * panthor_governor_core_mask_get() - Read the core mask value from register
 *
 * @client: Pointer to core mask client.
 *
 * This function must be called only when register is accessible.
 *
 * Return: Core mask value.
 */
static u64 panthor_governor_core_mask_get(struct panthor_governor_core_mask_client *client)
{
	lockdep_assert_held(&client->lock);

	if (WARN_ONCE(IS_ERR_OR_NULL(client->core_mask_reg), "core mask reg not accessible."))
		return 0;

	return gpu_readq(client->core_mask_reg);
}

/**
 * core_mask_update() - Internal implementation for core mask register write.
 *
 * @client: Pointer to core mask client.
 * @target_core_mask: Core mask value to write
 *
 * Return: 0 on success, error code otherwise.
 */
static int core_mask_update(struct panthor_governor_core_mask_client *client,
			    u64 target_core_mask)
{
	if (IS_ERR_OR_NULL(client) ||
	    WARN_ONCE(IS_ERR_OR_NULL(client->core_mask_reg), "core mask reg not accessible."))
		return -EINVAL;

	lockdep_assert_held(&client->lock);

	dev_dbg(client->dev, "current_core_mask: 0x%llX, target_core_mask: 0x%llX",
		client->current_core_mask, target_core_mask);

	trace_panthor_governor_set_core_mask(client->dev, target_core_mask);

	gpu_writeq(target_core_mask, client->core_mask_reg);

	return 0;
}

int panthor_governor_core_mask_update(struct panthor_governor_core_mask_client *client,
				      u64 target_core_mask)
{
	int err = 0;

	if (IS_ERR_OR_NULL(client) || !client->funcs.update || !client->funcs.get)
		return -EINVAL;

	lockdep_assert_held(&client->lock);

	if (client->funcs.get(client) != target_core_mask) {
		err = client->funcs.update(client, target_core_mask);

		if (!err)
			client->current_core_mask = target_core_mask;
	}

	return err;
}

static ssize_t cur_core_mask_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct panthor_governor_core_mask_client *sysfs_client =
		panthor_governor_get_sysfs_client(dev);
	int err;
	u64 new_core_mask;

	if (WARN_ON(IS_ERR_OR_NULL(sysfs_client)))
		return -EIO;

	err = pm_runtime_resume_and_get(sysfs_client->dev);
	if (err) {
		dev_err(sysfs_client->dev, "RPM resume and get failed (error:%d)", err);
		return err;
	}

	err = kstrtou64(buf, 0, &new_core_mask);
	if (err) {
		dev_err(sysfs_client->dev, "Couldn't process core mask sysfs write operation.");
		goto exit;
	}

	mutex_lock(&sysfs_client->lock);
	/* A non-zero new_core_mask value makes core_mask to be controlled exclusively by sysfs
	 * (i.e. devfreq core mask updates are disabled by setting sysfs_client->active to false).
	 * A zero new_core_mask reevaluates the possibility of devfreq core mask updates by checking
	 * sysfs_client's function pointers availability.
	 */
	sysfs_client->active =
		new_core_mask ? false : (sysfs_client->funcs.update || sysfs_client->funcs.get);
	if (new_core_mask && sysfs_client->funcs.update) {
		err = panthor_governor_core_mask_update(sysfs_client, new_core_mask);
		if (err)
			dev_err(sysfs_client->dev,
				"Couldn't update core mask via sysfs, err %d.", err);
	}
	mutex_unlock(&sysfs_client->lock);
exit:
	pm_runtime_put(sysfs_client->dev);

	return err ? err : count;
}

static ssize_t cur_core_mask_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct panthor_governor_core_mask_client *sysfs_client =
		panthor_governor_get_sysfs_client(dev);

	if (WARN_ON(IS_ERR_OR_NULL(sysfs_client)))
		return -EIO;

	if (pm_runtime_get_if_in_use(sysfs_client->dev) > 0) {
		scoped_guard(mutex, &sysfs_client->lock) {
			if (sysfs_client->funcs.get)
				sysfs_client->current_core_mask =
					sysfs_client->funcs.get(sysfs_client);
		}
		pm_runtime_put(sysfs_client->dev);
	}

	return sysfs_emit(buf, "0x%llX\n", sysfs_client->current_core_mask);
}

static DEVICE_ATTR_RW(cur_core_mask);

static struct attribute *cur_core_mask_attrs[] = {
	&dev_attr_cur_core_mask.attr,
	NULL,
};

static const struct attribute_group cur_core_mask_attr_group = {
	.attrs = cur_core_mask_attrs,
};

int panthor_governor_core_mask_opp_get(struct panthor_governor_core_mask_client *client,
					struct devfreq_dev_status *status, u64 *core_mask,
					u32 *threshold)
{
	u32 utilization;
	int i, j;

	if (IS_ERR_OR_NULL(client) || IS_ERR_OR_NULL(status) || IS_ERR_OR_NULL(core_mask) ||
	    IS_ERR_OR_NULL(threshold))
		return -EINVAL;

	if (IS_ERR_OR_NULL(client->opp_table)) {
		dev_err(client->dev, "Missing DTB entry: core-mask-operating-points");

		return -EINVAL;
	}

	utilization = mul_u64_u32_div(status->busy_time, 100, status->total_time);

	for (i = 0; i < client->opp_count; i++) {
		if (client->opp_table[i].freq != status->current_frequency)
			continue;

		for (j = 0; j < client->opp_table[i].core_masks_count; j++) {
			*core_mask = client->opp_table[i].core_masks[j];
			*threshold = client->opp_table[i].thresholds[j];

			if (j && (utilization < client->opp_table[i].thresholds[j])) {
				*core_mask = client->opp_table[i].core_masks[j - 1];
				*threshold = client->opp_table[i].thresholds[j - 1];
				goto out;
			}
		}

		goto out;
	}

	dev_err(client->dev, "Invalid core-mask-table: frequency (%luHz) not found",
		status->current_frequency);

	return -EINVAL;

out:
	dev_dbg(client->dev,
		"core_mask: 0x%llx, utilization: %u, threshold: %d, busy_time: %lu, total_time: %lu",
		*core_mask, utilization, *threshold, status->busy_time, status->total_time);

	return 0;
}

int panthor_governor_core_mask_register(struct panthor_governor_core_mask_client *client)
{
	struct devfreq *dfdev;
	int ret;

	if (IS_ERR_OR_NULL(client))
		return -EINVAL;

	if (IS_ERR_OR_NULL(client->dev))
		return -EINVAL;

	if (!client->active)
		return 0;

	dfdev = devfreq_get_devfreq_by_node(client->dev->of_node);
	if (IS_ERR_OR_NULL(dfdev))
		return -ENODEV;

	ret = sysfs_create_group(&dfdev->dev.kobj, &cur_core_mask_attr_group);

	list_add(&client->link, &sysfs_client_list_head);

	/* Init core_mask_reg by setting it to the lowest defined OPP. */
	scoped_guard(mutex, &client->lock)
		panthor_governor_core_mask_update(client, get_core_mask_lowest_opp(client));

	return ret;
}

void panthor_governor_core_mask_unregister(struct panthor_governor_core_mask_client *client)
{
	struct devfreq *dfdev;

	if (IS_ERR_OR_NULL(client))
		return;

	if (IS_ERR_OR_NULL(client->dev))
		return;

	if (!client->active)
		return;

	dfdev = devfreq_get_devfreq_by_node(client->dev->of_node);
	if (IS_ERR_OR_NULL(dfdev))
		return;

	sysfs_remove_group(&dfdev->dev.kobj, &cur_core_mask_attr_group);

	list_del_init(&client->link);
}

static void
panthor_governor_core_mask_opp_table_term(struct panthor_governor_core_mask_client *client)
{
	int i;

	if (IS_ERR_OR_NULL(client))
		return;

	for (i = 0; i < client->opp_count; i++) {
		devm_kfree(client->dev, client->opp_table[i].core_masks);
		devm_kfree(client->dev, client->opp_table[i].thresholds);
	}

	devm_kfree(client->dev, client->opp_table);
	client->opp_table = NULL;
	client->opp_count = 0;
}

static int
panthor_governor_core_mask_opp_table_init(struct panthor_governor_core_mask_client *client)
{
	struct device_node *opp_table_np =
		of_parse_phandle(client->dev->of_node, "core-mask-operating-points", 0);
	struct device_node *np;
	int i = 0;
	int j;
	int ret;

	if (IS_ERR_OR_NULL(opp_table_np))
		return -EINVAL;

	client->opp_count = of_get_child_count(opp_table_np);

	if (!client->opp_count)
		return -EINVAL;

	client->opp_table = devm_kzalloc(
		client->dev, client->opp_count * sizeof(*client->opp_table), GFP_KERNEL);
	if (IS_ERR_OR_NULL(client->opp_table))
		return -ENOMEM;

	for_each_available_child_of_node(opp_table_np, np) {
		ret = of_property_read_u64(np, "opp-hz", &client->opp_table[i].freq);
		if (ret) {
			dev_err(client->dev, "Failed to parse opp-hz:%d for %d-th OPP", ret, i);

			of_node_put(np);

			goto exit_kfree_opp_table;
		}

		ret = of_property_count_elems_of_size(np, "opp-core-masks",
						      sizeof(*client->opp_table[i].core_masks));
		if (ret <= 0) {
			dev_err(client->dev,
				"Invalid number of elements in opp-core-masks:%d for %d-th OPP",
				ret, i);

			of_node_put(np);

			goto exit_kfree_opp_table;
		}
		client->opp_table[i].core_masks_count = ret;

		client->opp_table[i].core_masks =
			devm_kzalloc(client->dev,
				     client->opp_table[i].core_masks_count *
					     sizeof(*client->opp_table[i].core_masks),
				     GFP_KERNEL);
		if (IS_ERR_OR_NULL(client->opp_table[i].core_masks)) {
			ret = -ENOMEM;
			goto exit_kfree_opp_table;
		}

		ret = of_property_read_u64_array(np, "opp-core-masks",
						 client->opp_table[i].core_masks,
						 client->opp_table[i].core_masks_count);
		if (ret) {
			dev_err(client->dev, "Failed to parse opp-core-mask:%d for %d-th OPP",
				ret, i);

			of_node_put(np);

			goto exit_kfree_entries;
		}

		client->opp_table[i].thresholds =
			devm_kzalloc(client->dev,
				     client->opp_table[i].core_masks_count *
					     sizeof(*client->opp_table[i].thresholds),
				     GFP_KERNEL);
		if (IS_ERR_OR_NULL(client->opp_table[i].thresholds)) {
			ret = -ENOMEM;
			goto exit_kfree_entries;
		}

		ret = of_property_read_u32_array(np, "opp-thresholds",
						 client->opp_table[i].thresholds,
						 client->opp_table[i].core_masks_count);
		if (ret) {
			dev_err(client->dev, "Failed to parse opp-thresholds:%d for %d-th OPP",
				ret, i);

			of_node_put(np);

			goto exit_kfree_entries;
		}

		for (j = 0; j < client->opp_table[i].core_masks_count; j++) {
			if (client->opp_table[i].thresholds[j] > 100) {
				dev_err(client->dev,
					"Invalid opp-thresholds value:%u for %d-th OPP",
					client->opp_table[i].thresholds[j], i);

				ret = -EINVAL;

				goto exit_kfree_entries;
			}

			dev_info(client->dev,
				 "core_mask: %llx for threshold:%u for %d-th OPP",
				 client->opp_table[i].core_masks[j],
				 client->opp_table[i].thresholds[j], i);
		}

		i++;
	}

	return 0;

exit_kfree_entries:
	while (i-- > 0) {
		if (client->opp_table[i].core_masks)
			devm_kfree(client->dev, client->opp_table[i].core_masks);
		if (client->opp_table[i].thresholds)
			devm_kfree(client->dev, client->opp_table[i].thresholds);
	}

exit_kfree_opp_table:
	devm_kfree(client->dev, client->opp_table);
	client->opp_table = NULL;
	client->opp_count = 0;

	return ret;
}

void panthor_governor_core_mask_resume(struct panthor_governor_core_mask_client *client)
{
	scoped_guard(mutex, &client->lock)
		panthor_governor_core_mask_update(client, client->current_core_mask);
}

void panthor_governor_core_mask_term(struct panthor_governor_core_mask_client *client)
{
	struct device *dev;

	if (IS_ERR_OR_NULL(client))
		return;

	if (IS_ERR_OR_NULL(client->dev))
		return;

	dev = client->dev;

	panthor_governor_core_mask_opp_table_term(client);
	devm_kfree(dev, client);
}

struct panthor_governor_core_mask_client *
panthor_governor_core_mask_init(struct platform_device *pdev, int idx,
				struct panthor_governor_core_mask_client_funcs *core_mask_funcs)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(&pdev->dev);
	struct panthor_governor_core_mask_client *client;
	u64 gov_features;
	int ret;

	client = devm_kzalloc(&pdev->dev, sizeof(*client), GFP_KERNEL);

	if (ZERO_OR_NULL_PTR(client))
		return ERR_PTR(-ENOMEM);

	client->dev = &pdev->dev;
	mutex_init(&client->lock);

	if (!mdev->gov_reg || !device_property_read_bool(&pdev->dev, "core-mask-operating-points"))
		return client;

	if (mdev->nr_regs > 1)
		return client;

	if (WARN_ON(idx >= mdev->nr_regs)) {
		devm_kfree(&pdev->dev, client);
		return ERR_PTR(-EINVAL);
	}

	gov_features = gpu_readq(mdev->gov_reg[idx] + GOV_FEATURES);

	client->active = GOV_FEATURES_HAS_CORE_MASK(gov_features);

	dev_info(&pdev->dev, "GOV_FEATURES.CORE_MASK=%u", client->active);

	if (!client->active)
		return client;

	ret = panthor_governor_core_mask_opp_table_init(client);
	if (ret) {
		devm_kfree(&pdev->dev, client);
		return ERR_PTR(ret);
	}

	if (core_mask_funcs) {
		client->funcs = *core_mask_funcs;
		return client;
	}

	client->core_mask_reg = (mdev->gov_reg[idx] + GOV_CORE_MASK);
	client->funcs.update = &core_mask_update;
	client->funcs.get = &panthor_governor_core_mask_get;

	return client;
}
