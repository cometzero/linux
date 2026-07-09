// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2024 ARM Limited. All rights reserved. */

#include "panthor_governor_device.h"

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/version.h>

static int panthor_governor_device_probe(struct platform_device *pdev)
{
	struct panthor_governor_device_cfg cfg = { NULL };
	int ret;

	if (IS_ERR_OR_NULL(pdev))
		return -EINVAL;

	ret = panthor_governor_device_init(pdev, &cfg);
	if (ret)
		return ret;

	ret = panthor_governor_device_register(pdev);
	if (ret)
		goto exit_governor_device_term;

	return 0;

exit_governor_device_term:
	panthor_governor_device_term(pdev);

	return ret;
}

static void panthor_governor_device_remove(struct platform_device *pdev)
{
	if (likely(pdev)) {
		panthor_governor_device_unregister(pdev);
		panthor_governor_device_term(pdev);
	}
}

static const struct of_device_id panthor_governor_device_of_match[] = {
	{ .compatible = "arm,mali-gpu-governor" },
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
		.name = "panthor-governor",
		.pm = pm_ptr(&panthor_governor_pm_ops),
		.of_match_table = panthor_governor_device_of_match,
	},
};
module_platform_driver(panthor_governor_device_platdrv);

MODULE_DESCRIPTION("Panthor Governor module");
MODULE_AUTHOR("ARM Ltd.");
MODULE_LICENSE("Dual MIT/GPL");
