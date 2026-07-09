// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2024 ARM Limited. All rights reserved. */

#include "panthor_governor_core_mask.h"
#include "panthor_governor_device.h"
#include "panthor_governor_hw_access.h"
#include "panthor_governor_ipa.h"
#include "panthor_governor_trace.h"

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/devfreq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/version.h>
#include <linux/sysfs.h>
#include <kunit/visibility.h>

#include <uapi/drm/panthor_drm.h>

#ifndef DEVFREQ_GOV_SIMPLE_ONDEMAND
#define DEVFREQ_GOV_SIMPLE_ONDEMAND "simple_ondemand"
#endif

static int utilization_mode_set(const char *val, const struct kernel_param *kp)
{
	enum utilization_mode *mode = kp->arg;

	if (!strcmp(val, "SUMUP"))
		*mode = SUMUP;
	else if (!strcmp(val, "BUSIEST"))
		*mode = BUSIEST;
	else if (!strcmp(val, "AVERAGE"))
		*mode = AVERAGE;
	else
		return -EINVAL;

	return 0;
}

static int utilization_mode_get(char *buffer, const struct kernel_param *kp)
{
	enum utilization_mode mode = *(enum utilization_mode *)kp->arg;
	const char *name = "SUMUP";

	switch (mode) {
	case SUMUP:
		name = "SUMUP";
		break;
	case BUSIEST:
		name = "BUSIEST";
		break;
	case AVERAGE:
		name = "AVERAGE";
		break;
	default:
		name = "SUMUP";
		break;
	}

	return sysfs_emit(buffer, "%s\n", name);
}

static const struct kernel_param_ops utilization_mode_ops = {
	.set = utilization_mode_set,
	.get = utilization_mode_get,
};

MODULE_PARM_DESC(utilization_mode,
		 "Utilization mode for multiple-partition GPU (SUMUP, BUSIEST or AVERAGE)");
static enum utilization_mode utilization_mode = SUMUP;
module_param_cb(utilization_mode, &utilization_mode_ops, &utilization_mode, 0444);

static atomic_t panthor_governor_pdev_count;

#if IS_ENABLED(CONFIG_DRM_PANTHOR_GOVERNOR_TEST)
static int panthor_governor_device_status(struct device *dev, struct devfreq_dev_status *status);
static int panthor_governor_device_target(struct device *dev, unsigned long *freq, u32 flags);

int __must_check panthor_governor_get_pdev_count(void)
{
	return atomic_read(&panthor_governor_pdev_count);
}
EXPORT_SYMBOL(panthor_governor_get_pdev_count);

int panthor_governor_test_device_status(struct device *dev, struct devfreq_dev_status *status)
{
	return panthor_governor_device_status(dev, status);
}
EXPORT_SYMBOL(panthor_governor_test_device_status);

int panthor_governor_test_device_target(struct device *dev, unsigned long *freq)
{
	return panthor_governor_device_target(dev, freq, 0);
}
EXPORT_SYMBOL(panthor_governor_test_device_target);
#endif

static int panthor_governor_gpu_turn_on(struct panthor_governor_device *mdev)
{
	int ret;

	if (mdev->regulator_data.regulator) {
		ret = regulator_enable(mdev->regulator_data.regulator);
		if (ret) {
			dev_err(mdev->dev, "failed to enable regulator (err:%d)", ret);
			return ret;
		}
	}

	ret = clk_prepare_enable(mdev->clk);
	if (ret) {
		dev_err(mdev->dev, "failed to enable clk (err:%d)", ret);
		if (mdev->regulator_data.regulator)
			regulator_disable(mdev->regulator_data.regulator);
		return ret;
	}

	return ret;
}

static int panthor_governor_gpu_turn_off(struct panthor_governor_device *mdev)
{
	int ret = 0;

	clk_disable_unprepare(mdev->clk);

	if (mdev->regulator_data.regulator) {
		ret = regulator_disable(mdev->regulator_data.regulator);
		if (ret) {
			dev_err(mdev->dev, "failed to disable regulator (err:%d)", ret);
			clk_prepare_enable(mdev->clk);
		}
	}

	return ret;
}

/**
 * panthor_governor_of_parse_suppliers - Parse all suppliers under a given dependency node
 * @pdev: Platform device pointer
 * @dev: OF device node pointing to the dependency structure
 *
 * Return:
 * * 0			- Success
 * * -EPROBE_DEFER	- Suppliers not ready
 * * -EINVAL		- Invalid configuration
 * * -ENOMEM		- Memory allocation failure
 */
static inline int __must_check panthor_governor_of_parse_suppliers(struct platform_device *pdev,
							  struct device_node *dev)
{
	struct device_node *suppliers;
	struct platform_device *supplier_pdev;
	struct platform_device **supplier_pdevs __free(kfree) = NULL;
	struct device_node *supplier = NULL;
	int num_suppliers;
	int ret = 0;

	suppliers = of_get_child_by_name(dev, "suppliers");
	if (!suppliers)
		return ret;

	num_suppliers = of_get_child_count(suppliers);
	if (!num_suppliers)
		goto out;

	supplier_pdevs = kcalloc(num_suppliers, sizeof(*supplier_pdevs), GFP_KERNEL);
	if (!supplier_pdevs) {
		ret = -ENOMEM;
		goto out;
	}

	/*
	 * Iterate through the list of suppliers and check if they are ready,
	 * if not, defer the probe.
	 */
	for (int i = 0; i < num_suppliers; i++) {
		struct device_node *remote = NULL;

		supplier = of_get_next_child(suppliers, supplier);
		if (!supplier)
			goto out;

		remote = of_parse_phandle(supplier, "remote", 0);
		if (!remote) {
			dev_err(&pdev->dev, "remote node not found");
			of_node_put(supplier);
			ret = -EINVAL;
			goto out;
		}
		supplier_pdev = of_find_device_by_node(remote);
		if (!supplier_pdev) {
			dev_err(&pdev->dev, "supplier device not found");
			of_node_put(remote);
			of_node_put(supplier);
			ret = -EINVAL;
			goto out;
		}
		if (!device_is_bound(&supplier_pdev->dev)) {
			dev_info(&pdev->dev, "supplier device(%s) not ready", supplier_pdev->name);
			put_device(&supplier_pdev->dev);
			of_node_put(remote);
			of_node_put(supplier);
			ret = -EPROBE_DEFER;
			goto out;
		}
		supplier_pdevs[i] = supplier_pdev;
		put_device(&supplier_pdev->dev);
		of_node_put(remote);
	}
	of_node_put(supplier);

	/*
	 * At this point all suppliers are ready, so go ahead and create device links
	 */
	for (int i = 0; i < num_suppliers; i++) {
		struct device *supp_dev = &supplier_pdevs[i]->dev;

		get_device(supp_dev);

		ret = pm_runtime_resume_and_get(supp_dev);
		if (ret) {
			put_device(supp_dev);
			dev_err(&pdev->dev, "Failed to resume supplier");
			goto out;
		}

		/*
		 * device link creation is not expected to fail at this point,
		 * so treat any failure as fatal.
		 */
		if (!device_link_add(&pdev->dev, supp_dev,
		       DL_FLAG_AUTOREMOVE_CONSUMER | DL_FLAG_PM_RUNTIME)) {
			pm_runtime_put_autosuspend(supp_dev);
			put_device(supp_dev);
			dev_err(&pdev->dev, "Failed to create device link");
			ret = -ENOMEM;
			goto out;
		}

		pm_runtime_put_autosuspend(supp_dev);
		put_device(supp_dev);
		dev_dbg(&pdev->dev, "device link created: %s <=> %s",
			supplier_pdevs[i]->name, pdev->name);
	}

out:
	if (suppliers)
		of_node_put(suppliers);
	return ret;
}

/**
 * panthor_governor_of_parse_deps - Parse dependencies for a device node
 * @pdev: Platform device pointer
 *
 * Return:
 * * 0			- Success
 * * -EPROBE_DEFER	- Dependecies not ready
 * * -EINVAL		- Invalid configuration
 * * -ENOMEM		- Memory allocation failure
 */
static inline int __must_check panthor_governor_of_parse_deps(struct platform_device *pdev)
{
	struct device_node *node = dev_of_node(&pdev->dev);
	struct device_node *dep_node = of_get_child_by_name(node, "deps");
	int ret = 0;

	if (!dep_node)
		return ret;

	ret = panthor_governor_of_parse_suppliers(pdev, dep_node);
	of_node_put(dep_node);
	if (ret && ret != -EPROBE_DEFER)
		dev_err(&pdev->dev, "Failed to parse dependencies");

	return ret;
}

static int panthor_governor_device_cur_freq(struct device *dev, unsigned long *freq)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(dev);

	*freq = mdev->current_frequency;

	return 0;
}

static u64 calculate_utilization(struct devfreq_dev_status *status)
{
	u64 utilization = 0;

	if (status->total_time)
		utilization = mul_u64_u64_div_u64(status->busy_time, 100, status->total_time);

	return utilization;
}

static u64 busiest_busy_time(struct panthor_governor_device *mdev)
{
	int i;
	u64 busy_time = 0;

	for (i = 0; i < mdev->nr_regs; i++)
		if (busy_time < mdev->status[i].busy_time)
			busy_time = mdev->status[i].busy_time;

	return busy_time;
}

static u64 sum_up_busy_time(struct panthor_governor_device *mdev)
{
	int i;
	u64 busy_time = 0;

	for (i = 0; i < mdev->nr_regs; i++)
		busy_time += mdev->status[i].busy_time;

	return busy_time;
}

static u64 average_busy_time(struct panthor_governor_device *mdev)
{
	return sum_up_busy_time(mdev) / mdev->nr_regs;
}

static void get_utilization(struct panthor_governor_device *mdev, struct devfreq_dev_status *status)
{
	u64 busy_time;

	switch (mdev->utilization_mode) {
	case SUMUP:
		busy_time = sum_up_busy_time(mdev);
		break;
	case BUSIEST:
		busy_time = busiest_busy_time(mdev);
		break;
	case AVERAGE:
		busy_time = average_busy_time(mdev);
		break;
	default:
		WARN_ONCE(true, "Invalid utilization option(%d)", mdev->utilization_mode);
		busy_time = 0;
	}

	/* Same DevFreq polling interval is used for multiple register pages.
	 * busy_time might be different depending workloads of partitions
	 * but total_time of each partition must be same since get_dev_status()
	 * will be called to calculate the utilization of all partitions at a time.
	 * Use the total_time of the 1st partition to return to DevFreq framework.
	 */
	status->total_time = mdev->status[0].total_time;
	status->busy_time = busy_time;

	if (status->busy_time > status->total_time)
		status->busy_time = status->total_time;
}

static int panthor_governor_device_status(struct device *dev, struct devfreq_dev_status *status)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(dev);
	struct panthor_governor_ipa_client *ipa;
	unsigned long core_mask_busy_time;
	u32 core_mask_threshold = 0;
	u64 target_core_mask = 0;
	int ret = 0, i;

	status->total_time = 0;
	status->busy_time = 0;
	status->current_frequency = mdev->current_frequency;

	if (pm_runtime_get_if_in_use(dev) <= 0)
		return 0;

	for (i = 0; i < mdev->nr_regs; i++) {
		ipa = mdev->ipa[i];
		if (ipa->funcs.get_status) {
			ret = ipa->funcs.get_status(ipa, &mdev->status[i]);
			if (ret)
				goto exit;
		}

		/* Note: ipa_client->funcs.get_status() might update status->current_frequency
		 * to the actual clock frequency. For the implementation integrity,
		 * status->current_frequency needs to be overwritten with mdev->current_frequency,
		 * which was targeted by panthor_governor_device_target().
		 */
		mdev->status[i].current_frequency = mdev->current_frequency;
		dev_dbg(dev, "partition[%d] - busy_time: %lu ns, total_time: %lu ns, utilization: %llu",
			i, mdev->status[i].busy_time, mdev->status[i].total_time,
			calculate_utilization(&mdev->status[i]));
	}

	scoped_guard(mutex, &mdev->core_mask->lock) {
		struct devfreq_dev_status *s;

		if (!mdev->core_mask->active)
			goto skip_core_mask;

		s = &mdev->status[0];

		ret = panthor_governor_core_mask_opp_get(mdev->core_mask, s,
							 &target_core_mask, &core_mask_threshold);

		if (ret < 0)
			goto exit;

		if (mdev->core_mask->current_core_mask != target_core_mask) {
			ret = panthor_governor_core_mask_update(mdev->core_mask, target_core_mask);

			if (ret)
				goto exit;

			/* Following a core mask update, the GPU utilization is likely
			 * to be affected. To prevent oscillation between OPPs, scale
			 * busy_time according to the threshold associated to the
			 * new core mask.
			 */
			core_mask_busy_time =
				mul_u64_u32_div(s->total_time, core_mask_threshold, 100);

			if (s->busy_time > core_mask_busy_time)
				s->busy_time = core_mask_busy_time;
		}
	}
skip_core_mask:

	get_utilization(mdev, status);

	dev_dbg(dev,
		"busy_time: %lu ns, total_time: %lu ns, current_frequency: %lu Hz, current_voltage: %lu, current_core_mask: 0x%llx, core_mask_threshold: %u, utilization: %llu",
		status->busy_time, status->total_time, status->current_frequency,
		mdev->current_voltage, mdev->core_mask->current_core_mask,
		core_mask_threshold, calculate_utilization(status));
	trace_panthor_governor_utilization(ipa->dev, status->busy_time,
					   status->total_time, status->current_frequency,
					   mdev->current_voltage,
					   mdev->core_mask->current_core_mask,
					   calculate_utilization(status));
exit:
	pm_runtime_put(dev);

	return ret;
}

static int panthor_governor_device_opp_get(struct device *dev, unsigned long *freq,
					    unsigned long *volt, u32 flags)
{
	struct dev_pm_opp *opp;
	int ret = 0;

	if (IS_ERR_OR_NULL(dev) || IS_ERR_OR_NULL(freq) || IS_ERR_OR_NULL(volt))
		return -EINVAL;

	opp = devfreq_recommended_opp(dev, freq, flags);

	if (IS_ERR_OR_NULL(opp)) {
		ret = PTR_ERR_OR_ZERO(opp);
		dev_err(dev, "Failed to get recommended opp: %d", ret);
		return ret;
	}

	*volt = dev_pm_opp_get_voltage(opp);

	dev_pm_opp_put(opp);

	if (!*freq)
		return -EINVAL;

	ret = dev_pm_genpd_set_performance_state(dev, *freq);
	if (ret && (ret != -ENODEV) && (ret != -EOPNOTSUPP))
		dev_err(dev, "Failed to set opp (%d) (target %lu)", ret, *freq);
	else
		ret = 0;

	dev_dbg(dev, "freq: %lu Hz, volt: %lu mV", *freq, *volt);

	return ret;
}

static int panthor_governor_device_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(dev);
	struct devfreq_dev_status status = { 0 };
	struct panthor_governor_ipa_client *ipa;
	unsigned long target_frequency = *freq;
	unsigned long target_voltage = 0;
	u32 core_mask_threshold = 0;
	u64 target_core_mask = 0;
	int ret, restore_ret, i;

	if (pm_runtime_get_if_in_use(dev) <= 0)
		return 0;

	ret = panthor_governor_device_opp_get(dev, &target_frequency, &target_voltage, flags);
	if (ret)
		goto exit;

	if (mdev->current_frequency != target_frequency) {
		/* Always call ipa->funcs.update() before dev_pm_opp_set_rate() */
		for (i = 0; i < mdev->nr_regs; i++) {
			ipa = mdev->ipa[i];
			if (ipa->active && ipa->funcs.update) {
				ret = ipa->funcs.update(ipa);

				if (ret)
					goto exit;
			}
		}

		ret = dev_pm_opp_set_rate(dev, target_frequency);
		if (ret) {
			dev_err(dev, "Cannot set frequency %lu Hz", target_frequency);
			goto exit;
		}
	}

	scoped_guard(mutex, &mdev->core_mask->lock) {
		if (!mdev->core_mask->active)
			goto skip_core_mask_update;

		/* The core mask OPP entry contains an array of core mask and thresholds.
		 * Make use of the first core mask value in the new Core Mask OPP entry.
		 *
		 * On new DevFreq OPP update, the core mask should be set to the
		 * first entry in the list, used between 0 and first threshold of
		 * utilization in percent.
		 *
		 * This is achieved by setting busy_time to 0 and the reference
		 * total_time to 1.
		 */
		status.total_time = 1;
		if (mdev->current_frequency <= target_frequency)
			status.busy_time = 0;
		else
			status.busy_time = status.total_time;
		status.current_frequency = target_frequency;

		ret = panthor_governor_core_mask_opp_get(mdev->core_mask, &status,
							 &target_core_mask, &core_mask_threshold);
		if (ret)
			goto exit_restore_rate;

		ret = panthor_governor_core_mask_update(mdev->core_mask, target_core_mask);

		if (ret)
			goto exit_restore_rate;
	}
skip_core_mask_update:

	*freq = target_frequency;
	mdev->current_frequency = target_frequency;
	mdev->current_voltage = target_voltage;

	goto exit;

exit_restore_rate:
	for (i = 0; i < mdev->nr_regs; i++) {
		ipa = mdev->ipa[i];
		if (ipa->active && ipa->funcs.update) {
			restore_ret = ipa->funcs.update(ipa);

			if (restore_ret)
				dev_err_once(dev, "Failed to restore ipa:%d: %d", i, restore_ret);
		}
	}

	restore_ret = dev_pm_opp_set_rate(dev, mdev->current_frequency);

	if (restore_ret)
		dev_err_once(dev, "Failed to restore frequency: %d", restore_ret);

exit:
	pm_runtime_put(dev);

	return ret;
}

static struct regulator *panthor_governor_device_regulator_init(struct device *dev,
								const char **regulator_name)
{
	struct regulator *regulator = NULL;
	int ret;

	if (!dev)
		return ERR_PTR(-EINVAL);

	ret = of_property_count_strings(dev->of_node, "clock-names");

	if (ret == -EINVAL) {
		dev_err(dev, "clock-names not exist");
		return ERR_PTR(ret);
	} else if (unlikely((ret == -ENODATA) || (ret == -EILSEQ))) {
		dev_err(dev, "clock-names does not have valid value: %d", ret);
		return ERR_PTR(ret);
	} else if (unlikely(ret != 1)) {
		dev_err(dev,
			"Invalid number of clocks and regulators: %d. Expecting one pair per instance",
			ret);
		return ERR_PTR(-EINVAL);
	}

	ret = of_property_read_string_index(dev->of_node, "clock-names", 0, regulator_name);
	if (unlikely(ret)) {
		dev_err(dev, "Failed to get string from clock-names: %d", ret);
		return ERR_PTR(ret);
	}

	regulator = devm_regulator_get_optional(dev, *regulator_name);
	if (IS_ERR(regulator)) {
		ret = PTR_ERR(regulator);
		if (ret == -ENODEV) {
			regulator = NULL;
			dev_info(dev, "Regulator (%s-supply) not found", *regulator_name);
			*regulator_name = NULL;
		} else
			dev_err(dev, "Failed to get (%s-supply) with err = %d",
				*regulator_name, ret);
	}

	return regulator;
}

static void panthor_governor_device_regulator_term(struct regulator *regulator)
{
	if (regulator)
		devm_regulator_put(regulator);
}

static struct clk *panthor_governor_device_clk_init(struct device *dev)
{
	return clk_get(dev, NULL);
}

static void panthor_governor_device_clk_term(struct clk *clk)
{
	clk_put(clk);
}

static int nr_reg_entries(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	const int naddr = of_n_addr_cells(np);
	const int nsize = of_n_size_cells(np);
	const int entry_size = (naddr + nsize) * sizeof(__be32);
	int nr_regs;

	nr_regs = of_property_count_elems_of_size(np, "reg", entry_size);
	if (nr_regs < 0)
		dev_err(&pdev->dev, "Failed to get number of entries of 'reg'");

	return nr_regs;
}

static int panthor_governor_device_ioremap_init(struct platform_device *pdev)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(&pdev->dev);
	const int nr_regs = nr_reg_entries(pdev);
	int i, ret = 0;
	int nr_partitions;

	if (nr_regs < 0)
		return nr_regs;

	dev_dbg(&pdev->dev, "Number of AM_GOVERNOR register pages:%d", nr_regs);

	mdev->gov_reg = devm_kzalloc(mdev->dev, sizeof(*mdev->gov_reg) * nr_regs, GFP_KERNEL);
	if (!mdev->gov_reg)
		return -ENOMEM;

	for (i = 0; i < nr_regs; i++) {
		struct resource *res;

		res = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (res == NULL) {
			dev_err(&pdev->dev, "Invalid I/O resource for page:%d", i);
			ret = -ENOENT;
			goto exit_unmap;
		}

		mdev->gov_reg[i] = ioremap(res->start, resource_size(res));
		if (IS_ERR_OR_NULL(mdev->gov_reg[i])) {
			dev_err(&pdev->dev, "Failed to ioremap for page:%d", i);
			mdev->gov_reg[i] = NULL;
			ret = -EIO;
			goto exit_unmap;
		}

		mdev->nr_regs++;
	}

	nr_partitions = gpu_readq(mdev->gov_reg[0] + GOV_DISCOVER_AM_UNIT_FEATURES);
	nr_partitions = NR_PARTITIONS(nr_partitions);
	if (nr_partitions != nr_regs) {
		dev_err(&pdev->dev, "%d pages in 'reg' different from nr of partitions:%d",
			nr_regs, nr_partitions);
		ret = -ENOENT;
		goto exit_unmap;
	}
	return 0;

exit_unmap:
	while (--i >= 0)
		if (mdev->gov_reg[i])
			iounmap(mdev->gov_reg[i]);
	return ret;
}

static void panthor_governor_device_ioremap_term(struct platform_device *pdev)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(&pdev->dev);
	int i;

	if (!mdev->gov_reg)
		return;

	for (i = 0; i < mdev->nr_regs; i++)
		if (mdev->gov_reg[i])
			iounmap(mdev->gov_reg[i]);
}

int panthor_governor_device_register(struct platform_device *const pdev)
{
	struct panthor_governor_device *mdev;
	void *devfreq_data = NULL;
	bool passive_gov = false;
	bool skip_gpu_turn_off = false;
	int ret, i;

	if (IS_ERR_OR_NULL(pdev))
		return -EINVAL;

	passive_gov = !device_property_read_bool(&pdev->dev, "reg");

	mdev = dev_get_drvdata(&pdev->dev);

	if (IS_ERR_OR_NULL(mdev->core_mask))
		return -EINVAL;

	if (mdev->regulator_data.regulator) {
		ret = dev_pm_opp_set_regulators(mdev->dev,
						(const char *[]){mdev->regulator_data.name, NULL});
		if (ret < 0) {
			dev_err(mdev->dev, "Failed to set regulators for PM OPP: err = %d", ret);
			return ret;
		}
		mdev->regulator_data.token = ret;
	}

	ret = dev_pm_opp_of_add_table(mdev->dev);
	if (ret) {
		dev_err(mdev->dev, "Failed to initialize OPP table from dts: err = %d", ret);
		goto exit_opp_put_regulator;
	}

	ret = panthor_governor_device_opp_get(mdev->dev, &mdev->current_frequency,
					       &mdev->current_voltage,
					       DEVFREQ_FLAG_LEAST_UPPER_BOUND);
	if (ret)
		goto exit_opp_of_remove_table;

	mdev->devfreq_profile.initial_freq = mdev->current_frequency;

	if (passive_gov) {
		struct devfreq_passive_data *passive_data;
		struct devfreq *dfdev;

		passive_data = devm_kzalloc(mdev->dev, sizeof(*passive_data), GFP_KERNEL);
		if (IS_ERR_OR_NULL(passive_data)) {
			ret = -ENOMEM;
			goto exit_opp_of_remove_table;
		}

		devfreq_data = passive_data;

		dfdev = devfreq_get_devfreq_by_node(pdev->dev.parent->of_node);
		if (IS_ERR_OR_NULL(dfdev)) {
			ret = -EPROBE_DEFER;
			goto exit_kfree_passive_data;
		}

		passive_data->parent = dfdev;

		passive_data->parent_type = DEVFREQ_PARENT_DEV;
	}

	mdev->devfreq = devm_devfreq_add_device(
		mdev->dev, &mdev->devfreq_profile,
		passive_gov ? DEVFREQ_GOV_PASSIVE : DEVFREQ_GOV_SIMPLE_ONDEMAND, devfreq_data);
	if (IS_ERR(mdev->devfreq)) {
		ret = PTR_ERR(mdev->devfreq);
		dev_err(mdev->dev, "Failed to add devfreq device: err = %d", ret);
		mdev->devfreq = NULL;
		goto exit_kfree_passive_data;
	}

	lockdep_register_key(&mdev->devfreq_lockdep_key);

	mutex_lock(&mdev->devfreq->lock);
	lockdep_set_class(&mdev->devfreq->lock, &mdev->devfreq_lockdep_key);
	mutex_unlock(&mdev->devfreq->lock);

	dev_info(mdev->dev, "DEVFREQ_GOV: %s",
		 passive_gov ? DEVFREQ_GOV_PASSIVE : DEVFREQ_GOV_SIMPLE_ONDEMAND);

	devfreq_suspend_device(mdev->devfreq);

	ret = panthor_governor_gpu_turn_on(mdev);
	if (ret)
		goto exit_devfreq_remove;

	ret = panthor_governor_core_mask_register(mdev->core_mask);
	if (ret) {
		dev_err(mdev->dev, "Failed to register core_mask");
		goto exit_gpu_turn_off;
	}

	for (i = 0; i < mdev->nr_regs; i++) {
		ret = panthor_governor_ipa_register(mdev->ipa[i], mdev->current_frequency);
		if (ret) {
			dev_err(mdev->dev, "Failed to register IPA:%d", i);
			goto exit_ipa_unregister;
		}
	}

	ret = panthor_governor_gpu_turn_off(mdev);
	if (ret) {
		skip_gpu_turn_off = true;
		goto exit_ipa_unregister;
	}


	pm_runtime_enable(mdev->dev);
	pm_runtime_set_autosuspend_delay(mdev->dev, 100);
	pm_runtime_use_autosuspend(mdev->dev);

	return ret;

exit_ipa_unregister:
	for (--i; i >= 0; i--)
		panthor_governor_ipa_unregister(mdev->ipa[i]);
	panthor_governor_core_mask_unregister(mdev->core_mask);

exit_gpu_turn_off:
	if (!skip_gpu_turn_off)
		panthor_governor_gpu_turn_off(mdev);

exit_devfreq_remove:
	devm_devfreq_remove_device(mdev->dev, mdev->devfreq);
	mdev->devfreq = NULL;

exit_kfree_passive_data:
	if (passive_gov && devfreq_data)
		devm_kfree(mdev->dev, devfreq_data);

exit_opp_of_remove_table:
	dev_pm_opp_of_remove_table(mdev->dev);

exit_opp_put_regulator:
	if (mdev->regulator_data.regulator)
		dev_pm_opp_put_regulators(mdev->regulator_data.token);

	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(panthor_governor_device_register);

void panthor_governor_device_unregister(struct platform_device *pdev)
{
	struct panthor_governor_device *mdev;
	void *devfreq_data;
	int i;

	if (WARN_ON(IS_ERR_OR_NULL(pdev)))
		return;

	mdev = dev_get_drvdata(&pdev->dev);

	pm_runtime_disable(mdev->dev);
	if (!pm_runtime_status_suspended(mdev->dev)) {
		int ret = panthor_governor_suspend(mdev->dev);

		if (ret)
			dev_err(mdev->dev, "Failed to suspend governor: %d", ret);
		pm_runtime_set_suspended(mdev->dev);
	}

	for (i = 0; i < mdev->nr_regs; i++)
		panthor_governor_ipa_unregister(mdev->ipa[i]);
	panthor_governor_core_mask_unregister(mdev->core_mask);

	if (mdev->devfreq) {
		devfreq_data = mdev->devfreq->data;
		devm_devfreq_remove_device(mdev->dev, mdev->devfreq);
		devm_kfree(mdev->dev, devfreq_data);
		mdev->devfreq = NULL;
	}

	lockdep_unregister_key(&mdev->devfreq_lockdep_key);

	dev_pm_opp_of_remove_table(mdev->dev);
	if (mdev->regulator_data.regulator)
		dev_pm_opp_put_regulators(mdev->regulator_data.token);
}
EXPORT_SYMBOL_IF_KUNIT(panthor_governor_device_unregister);

static void set_utilization_mode(struct panthor_governor_device *mdev)
{
	switch (utilization_mode) {
	case SUMUP:
	case BUSIEST:
	case AVERAGE:
		mdev->utilization_mode = utilization_mode;
		break;
	default:
		dev_warn(mdev->dev, "Unrecognized mode:%d. SUMUP will be used", utilization_mode);
		mdev->utilization_mode = SUMUP;
		break;
	}
}

int panthor_governor_device_init(struct platform_device *pdev,
				  struct panthor_governor_device_cfg *cfg)
{
	struct panthor_governor_device *mdev;
	struct device_node *dev_node;
	bool passive_gov;
	bool skip_gpu_turn_off = false;
	int ret = 0, i;

	if (IS_ERR_OR_NULL(cfg) || IS_ERR_OR_NULL(pdev))
		return -EINVAL;

	dev_node = pdev->dev.of_node;

	if (!dev_node) {
		dev_err(&pdev->dev, "Missing device tree data");
		return -EINVAL;
	}

	ret = panthor_governor_of_parse_deps(pdev);
	if (ret)
		return ret;

	passive_gov = !device_property_read_bool(&pdev->dev, "reg");
	mdev = devm_kzalloc(&pdev->dev, sizeof(*mdev), GFP_KERNEL);

	if (IS_ERR_OR_NULL(mdev))
		return -ENOMEM;

	mdev->dev = &pdev->dev;
	platform_set_drvdata(pdev, mdev);

	set_utilization_mode(mdev);
	mdev->regulator_data.regulator =
		panthor_governor_device_regulator_init(&pdev->dev, &mdev->regulator_data.name);

	if (IS_ERR(mdev->regulator_data.regulator)) {
		ret = PTR_ERR(mdev->regulator_data.regulator);
		goto exit_platform_set_drvdata;
	}

	mdev->clk = panthor_governor_device_clk_init(&pdev->dev);

	if (IS_ERR_OR_NULL(mdev->clk)) {
		ret = PTR_ERR_OR_ZERO(mdev->clk);
		dev_err(&pdev->dev, "Failed to get clock: err = %d", ret);
		goto exit_regulator_term;
	}

	if (cfg->funcs.governor)
		mdev->funcs = *cfg->funcs.governor;
	else if (!passive_gov) {
		mdev->funcs.ioremap_init = panthor_governor_device_ioremap_init;
		mdev->funcs.ioremap_term = panthor_governor_device_ioremap_term;
	}

	if (cfg->devfreq_profile)
		mdev->devfreq_profile = *(cfg->devfreq_profile);
	else {
		mdev->devfreq_profile = (struct devfreq_dev_profile){
			.get_cur_freq = panthor_governor_device_cur_freq,
			.get_dev_status = panthor_governor_device_status,
			.target = panthor_governor_device_target,
		};
		if (!passive_gov)
			mdev->devfreq_profile.polling_ms = PANTHOR_GOVERNOR_POLLING_MS_DEFAULT;
	}

	if (mdev->devfreq_profile.polling_ms &&
	    ((mdev->devfreq_profile.polling_ms < PANTHOR_GOVERNOR_POLLING_MS_MIN) ||
	     (mdev->devfreq_profile.polling_ms > PANTHOR_GOVERNOR_POLLING_MS_MAX))) {
		ret = -EINVAL;
		dev_err(mdev->dev,
			"DevFreq polling interval out of range: (req = %ums), (min = %ums), (max = %ums)",
			mdev->devfreq_profile.polling_ms, PANTHOR_GOVERNOR_POLLING_MS_MIN,
			PANTHOR_GOVERNOR_POLLING_MS_MAX);
		goto exit_clk_term;
	}

	if (mdev->funcs.ioremap_init) {
		ret = mdev->funcs.ioremap_init(pdev);

		if (ret)
			goto exit_clk_term;

		mdev->status = devm_kzalloc(mdev->dev,
					    sizeof(struct devfreq_dev_status) * mdev->nr_regs,
					    GFP_KERNEL);
		if (!mdev->status)
			goto exit_ioremap_term;
	}

	ret = panthor_governor_gpu_turn_on(mdev);
	if (ret)
		goto exit_ioremap_term;

	mdev->core_mask =
		panthor_governor_core_mask_init(pdev, 0, cfg->funcs.core_mask);
	if (IS_ERR_OR_NULL(mdev->core_mask)) {
		ret = PTR_ERR_OR_ZERO(mdev->core_mask);
		dev_err(&pdev->dev, "Failed to register core_mask");
		goto exit_gpu_turn_off;
	}

	mdev->ipa = devm_kzalloc(mdev->dev, sizeof(*mdev->ipa) * mdev->nr_regs, GFP_KERNEL);
	for (i = 0; i < mdev->nr_regs; i++) {
		mdev->ipa[i] = panthor_governor_ipa_init(pdev, i, cfg->funcs.ipa);
		if (IS_ERR_OR_NULL(mdev->ipa[i])) {
			ret = PTR_ERR_OR_ZERO(mdev->ipa[i]);
			dev_err(&pdev->dev, "Failed to initialize IPA:%d", i);
			goto exit_ipa_term;
		}
	}

	ret = panthor_governor_gpu_turn_off(mdev);
	if (ret) {
		skip_gpu_turn_off = true;
		goto exit_ipa_term;
	}
	atomic_inc(&panthor_governor_pdev_count);

	panthor_governor_trace_generic(mdev->dev, "probed");

	return ret;

exit_ipa_term:
	for (--i; i >= 0; i--)
		panthor_governor_ipa_term(mdev->ipa[i]);
	panthor_governor_core_mask_term(mdev->core_mask);
	mdev->core_mask = NULL;

exit_gpu_turn_off:
	if (!skip_gpu_turn_off)
		panthor_governor_gpu_turn_off(mdev);

exit_ioremap_term:
	if (mdev->funcs.ioremap_term)
		mdev->funcs.ioremap_term(pdev);

exit_clk_term:
	panthor_governor_device_clk_term(mdev->clk);

exit_regulator_term:
	panthor_governor_device_regulator_term(mdev->regulator_data.regulator);

exit_platform_set_drvdata:
	platform_set_drvdata(pdev, NULL);
	mdev->dev = NULL;

	devm_kfree(&pdev->dev, mdev);

	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(panthor_governor_device_init);

void panthor_governor_device_term(struct platform_device *pdev)
{
	struct panthor_governor_device *mdev;
	int i;

	if (WARN_ON(IS_ERR_OR_NULL(pdev)))
		return;

	mdev = platform_get_drvdata(pdev);

	for (i = 0; i < mdev->nr_regs; i++) {
		panthor_governor_ipa_term(mdev->ipa[i]);
		mdev->ipa[i] = NULL;
	}

	panthor_governor_core_mask_term(mdev->core_mask);
	mdev->core_mask = NULL;

	if (mdev->funcs.ioremap_term)
		mdev->funcs.ioremap_term(pdev);

	panthor_governor_device_clk_term(mdev->clk);
	panthor_governor_device_regulator_term(mdev->regulator_data.regulator);

	mdev->dev = NULL;

	devm_kfree(&pdev->dev, mdev);

	WARN_ON(atomic_dec_return(&panthor_governor_pdev_count) < 0);
}
EXPORT_SYMBOL_IF_KUNIT(panthor_governor_device_term);

int panthor_governor_prepare(struct device *dev)
{
	if (pm_runtime_suspended(dev)) {
		panthor_governor_trace_generic(dev, "prepare pm_runtime_suspended");
		return 1;
	}

	panthor_governor_trace_generic(dev, "prepare");
	return 0;
}

int panthor_governor_suspend(struct device *dev)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(dev);
	int ret = 0, i;

	if (mdev->devfreq)
		devfreq_suspend_device(mdev->devfreq);

	for (i = 0; i < mdev->nr_regs; i++) {
		struct panthor_governor_ipa_client *ipa = mdev->ipa[i];

		if (ipa->funcs.suspend) {
			ret = ipa->funcs.suspend(ipa);

			if (ret) {
				dev_err(dev, "Failed to suspend ipa:%d: %d", i, ret);
				return ret;
			}
		}
	}

	ret = panthor_governor_gpu_turn_off(mdev);

	panthor_governor_trace_generic(dev, "suspend");
	return ret;
}

int panthor_governor_resume(struct device *dev)
{
	struct panthor_governor_device *mdev = dev_get_drvdata(dev);
	int ret = 0, i;

	ret = panthor_governor_gpu_turn_on(mdev);
	if (ret)
		return ret;

	for (i = 0; i < mdev->nr_regs; i++) {
		struct panthor_governor_ipa_client *ipa = mdev->ipa[i];

		if (ipa->funcs.resume) {
			ret = ipa->funcs.resume(ipa, mdev->current_frequency);

			if (ret) {
				dev_err(dev, "Failed to resume ipa:%d: %d", i, ret);
				return panthor_governor_gpu_turn_off(mdev);
			}
		}
	}

	panthor_governor_core_mask_resume(mdev->core_mask);

	if (mdev->devfreq)
		devfreq_resume_device(mdev->devfreq);

	panthor_governor_trace_generic(dev, "resume");
	return ret;
}
