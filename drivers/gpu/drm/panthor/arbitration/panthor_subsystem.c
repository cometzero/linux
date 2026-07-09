// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/interrupt.h>
#include <linux/platform_device.h>

#include "panthor_subsystem.h"

struct panthor_subsystem *
panthor_subsystem_create(struct device *dev, struct resource *res)
{
	struct panthor_subsystem *subsys;
	struct irq_data *irqdata;
	int irq;
	void __iomem *iomem;
	int ret;

	if (!dev->parent)
		return ERR_PTR(-EINVAL);

	subsys = devm_kzalloc(dev, sizeof(*subsys), GFP_KERNEL);
	if (!subsys)
		return ERR_PTR(-ENOMEM);

	iomem = devm_ioremap(dev, res->start, resource_size(res));
	if (!iomem) {
		dev_err(dev, "Failed to ioremap %s", res->name);
		return ERR_PTR(-ENOMEM);
	}

	/* Check for valid AM_ID on this resource */
	ret = panthor_am_discover_init(&subsys->props, iomem);
	if (ret) {
		dev_warn(dev, "Invalid AM_ID for %s @ 0x%llx", res->name,
			 res->start);
		return ERR_PTR(ret);
	}

	irq = platform_get_irq_byname(to_platform_device(dev->parent), res->name);
	if (irq < 0) {
		dev_err(dev, "Failed to get IRQ for %s", res->name);
		ret = irq;
		return ERR_PTR(ret);
	}

	subsys->irq.num = irq;
	irqdata = irq_get_irq_data((unsigned int)irq);
	if (irqdata)
		subsys->irq.flags = irqd_get_trigger_type(irqdata);

	subsys->dev = dev;
	subsys->iomem = iomem;

	INIT_LIST_HEAD(&subsys->node);

	return subsys;
}

void panthor_subsystem_destroy(struct panthor_subsystem *s)
{
	struct device *dev = s->dev;

	if (!dev || list_empty(&s->node))
		return;

	list_del_init(&s->node);
}
