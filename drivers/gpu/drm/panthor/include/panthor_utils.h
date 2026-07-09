/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

/*
 * Helper functions for parsing custom device tree properties.
 */

#ifndef _PANTHOR_UTILS_H_
#define _PANTHOR_UTILS_H_

#include <linux/device.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

/**
 * panthor_of_parse_suppliers - Parse all suppliers under a given dependency node
 * @pdev: Platform device pointer
 * @dev: OF device node pointing to the dependency structure
 *
 * Return:
 * * 0			- Success
 * * -EPROBE_DEFER	- Suppliers not ready
 * * -EINVAL		- Invalid configuration
 * * -ENOMEM		- Memory allocation failure
 */
static inline int __must_check panthor_of_parse_suppliers(struct platform_device *pdev,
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
			dev_err(&pdev->dev, "failed to resume supplier");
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
			dev_err(&pdev->dev, "failed to create device link");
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
 * panthor_of_parse_deps - Parse dependencies for a device node
 * @pdev: Platform device pointer
 *
 * Return:
 * * 0			- Success
 * * -EPROBE_DEFER	- Dependecies not ready
 * * -EINVAL		- Invalid configuration
 * * -ENOMEM		- Memory allocation failure
 */
static inline int __must_check panthor_of_parse_deps(struct platform_device *pdev)
{
	struct device_node *node = dev_of_node(&pdev->dev);
	struct device_node *dep_node = of_get_child_by_name(node, "deps");
	int ret = 0;

	if (!dep_node)
		return ret;

	ret = panthor_of_parse_suppliers(pdev, dep_node);
	of_node_put(dep_node);
	if (ret && ret != -EPROBE_DEFER)
		dev_err(&pdev->dev, "failed to parse dependencies");

	return ret;
}

#endif /* _PANTHOR_UTILS_H_ */
