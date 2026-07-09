// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/of.h>

#include "am/panthor_am_discover.h"

#include "panthor_assign.h"

#define FIELD_STRIDE				4
#define FIELD_MASK				GENMASK(3, 0)

#define MAX_BUS_COUNT				2
#define AM_RESOURCE_GROUP_BUS			0x40
#define   AM_RG_BUS_MASK			BIT(0)
#define   AM_RESOURCE_GROUP_BUS_GET(x, n)	(((x) >> ((n) * FIELD_STRIDE)) & AM_RG_BUS_MASK)
#define   AM_RESOURCE_GROUP_BUS_SET(n, v)	(((v) & AM_RG_BUS_MASK) << ((n) * FIELD_STRIDE))

#define AM_PARTITION_RESOURCE_GROUP		0x44

#define AM_SLICE_RESOURCE_GROUP			0x48

#define AM_AW_RESOURCE_GROUP			0x80
#define   AM_AW_PER_U64				(64 / FIELD_STRIDE)

#define AM_SLICE_CORE_DISABLE(n)		(0x100 + (0x8 * n))
#define   AM_SLICE_CORE_DISABLE_COUNT		8

#define U64_PER_U128				2
#define PRINT_BUF_SIZE				512

struct panthor_assign_regs {
	u32 am_resource_group_bus;
	u32 am_partition_resource_group;
	u32 am_slice_resource_group;
	u64 am_aw_resource_group[U64_PER_U128];
	u64 am_slice_core_disable[AM_SLICE_CORE_DISABLE_COUNT];
};

struct panthor_assign {
	struct device *dev;
	void __iomem *iomem;
	struct panthor_am_discover props;

	struct panthor_assign_regs regs;
	struct panthor_assign_regs dt_config;
};

static int print_rg_field(char *buf, size_t sz, u8 rg, u64 mask, u8 count, int from)
{
	int c = 0;

	for (int i = from; i < count; i++, mask >>= FIELD_STRIDE) {
		u8 val = mask & FIELD_MASK;

		if (i > 0)
			c += scnprintf(&buf[c], sz - c, " ");

		if (val == rg)
			c += scnprintf(&buf[c], sz - c, "%d", i);
		else
			c += scnprintf(&buf[c], sz - c, i < 10 ? " " : "  ");
	}

	return c;
}

static void print_config(struct panthor_assign *assign, struct panthor_assign_regs *regs)
{
	const char *bus_names[MAX_BUS_COUNT] = { "A", "B" };
	u8 partition_count = AM_UNIT_FEATURES_PARTITIONS(assign->props.am_unit_features);
	u8 slice_count = AM_UNIT_FEATURES_SLICES(assign->props.am_unit_features);
	u8 aw_count = AM_UNIT_FEATURES_ACCESS_WINDOWS(assign->props.am_unit_features);
	u8 rg_count = AM_UNIT_FEATURES_RESOURCE_GROUPS(assign->props.am_unit_features);
	char buf[PRINT_BUF_SIZE];
	u32 c = 0;

	for (u8 rg = 0; rg < rg_count; rg++) {
		u8 bus = AM_RESOURCE_GROUP_BUS_GET(regs->am_resource_group_bus, rg);

		c += scnprintf(&buf[c], PRINT_BUF_SIZE - c, "RG%d BUS[%s]", rg, bus_names[bus]);

		c += scnprintf(&buf[c], PRINT_BUF_SIZE - c, " S[");
		c += print_rg_field(&buf[c], PRINT_BUF_SIZE - c, rg,
				    regs->am_slice_resource_group,
				    slice_count, 0);

		c += scnprintf(&buf[c], PRINT_BUF_SIZE - c, "] P[");
		c += print_rg_field(&buf[c], PRINT_BUF_SIZE - c, rg,
				    regs->am_partition_resource_group,
				    partition_count, 0);

		c += scnprintf(&buf[c], PRINT_BUF_SIZE - c, "] W[");
		for (int i = 0; i < U64_PER_U128; i++) {
			c += print_rg_field(&buf[c], PRINT_BUF_SIZE - c, rg,
					    regs->am_aw_resource_group[i],
					    aw_count, i * AM_AW_PER_U64);
		}

		c += scnprintf(&buf[c], PRINT_BUF_SIZE - c, "]\n");
	}

	dev_info(assign->dev, "Resource Group Assignment:-\n%s", buf);
}

static int validate_assignment(struct panthor_assign *assign, int from,
			       u64 mask, u8 src_count, u8 dst_count,
			       const char *src_name, const char *dst_name)
{
	for (int i = from; mask; i++, mask >>= FIELD_STRIDE) {
		u8 val = mask & FIELD_MASK;

		/* check that assignment source exists */
		if (i >= src_count) {
			dev_err(assign->dev,
				"Unable to assign %s %d to %s %u: (max %u %s)",
				src_name, i, dst_name, val, src_count, src_name);
			return -ENOENT;
		}

		/* check that the assignment target is valid */
		if (val >= dst_count) {
			dev_err(assign->dev,
				"Unable to assign %s %d to %s %u (max %u %s)",
				src_name, i, dst_name, val, dst_count, dst_name);
			return -EINVAL;
		}
	}
	return 0;
}

static int panthor_assign_validate_registers(struct panthor_assign *assign,
					     struct panthor_assign_regs *regs)
{
	u8 partition_count, aw_count, slice_count, rg_count;
	int ret;

	/* Parse necessary fields to check for valid values */
	partition_count = AM_UNIT_FEATURES_PARTITIONS(assign->props.am_unit_features);
	aw_count = AM_UNIT_FEATURES_ACCESS_WINDOWS(assign->props.am_unit_features);
	slice_count = AM_UNIT_FEATURES_SLICES(assign->props.am_unit_features);
	rg_count = AM_UNIT_FEATURES_RESOURCE_GROUPS(assign->props.am_unit_features);

	/* Validate field values */
	ret = validate_assignment(assign, 0, regs->am_resource_group_bus,
				  rg_count, MAX_BUS_COUNT, "RG", "bus");
	if (ret)
		return ret;

	ret = validate_assignment(assign, 0, regs->am_partition_resource_group,
				  partition_count, rg_count, "partition", "RG");
	if (ret)
		return ret;

	ret = validate_assignment(assign, 0, regs->am_slice_resource_group,
				  slice_count, rg_count, "slice", "RG");
	if (ret)
		return ret;

	for (int idx = 0; idx < U64_PER_U128; idx++) {
		ret = validate_assignment(assign, idx * AM_AW_PER_U64,
					  regs->am_aw_resource_group[idx],
					  aw_count, rg_count, "AW", "RG");
		if (ret)
			return ret;
	}

	return 0;
}

static int panthor_assign_device_tree_init(struct panthor_assign *assign)
{
	struct device_node *np = assign->dev->of_node;
	struct panthor_assign_regs *regs = &assign->dt_config;
	int ret;

	ret = of_property_read_u32(np, "am-resource-group-bus",
				   &regs->am_resource_group_bus);
	if (ret < 0 && ret != -EINVAL) {
		dev_err(assign->dev,
			"am-resource-group-bus improperly formed (err=%d)",
			ret);
		return ret;
	}

	ret = of_property_read_u32(np, "am-partition-resource-group",
				   &regs->am_partition_resource_group);
	if (ret < 0 && ret != -EINVAL) {
		dev_err(assign->dev,
			"am-partition-resource-group improperly formed (err=%d)",
			ret);
		return ret;
	}

	ret = of_property_read_u32(np, "am-slice-resource-group",
				   &regs->am_slice_resource_group);
	if (ret < 0 && ret != -EINVAL) {
		dev_err(assign->dev,
			"am-slice-resource-group improperly formed (err=%d)",
			ret);
		return ret;
	}

	ret = of_property_read_variable_u64_array(np, "am-aw-resource-group",
					 regs->am_aw_resource_group,
					 1, U64_PER_U128);
	if (ret < 0 && ret != -EINVAL) {
		dev_err(assign->dev,
			"am-aw-resource-group improperly formed (err=%d)", ret);
		return ret;
	}

	ret = of_property_read_u64_array(np, "am-slice-core-disable",
					 regs->am_slice_core_disable,
					 AM_SLICE_CORE_DISABLE_COUNT);
	if (ret < 0 && ret != -EINVAL) {
		dev_err(assign->dev,
			"am-slice-core-disable improperly formed (err=%d)", ret);
		return ret;
	}

	return panthor_assign_validate_registers(assign, regs);
}

static void assign_regs_apply(struct panthor_assign *assign,
				      struct panthor_assign_regs *regs)
{
	u8 slice_count = AM_UNIT_FEATURES_SLICES(assign->props.am_unit_features);

	gpu_write(assign->iomem, AM_RESOURCE_GROUP_BUS, regs->am_resource_group_bus);
	gpu_write(assign->iomem, AM_PARTITION_RESOURCE_GROUP, regs->am_partition_resource_group);
	gpu_write(assign->iomem, AM_SLICE_RESOURCE_GROUP, regs->am_slice_resource_group);

	gpu_write128(assign->iomem, AM_AW_RESOURCE_GROUP, regs->am_aw_resource_group);

	for (int ci = 0; ci < slice_count; ci++)
		gpu_write64(assign->iomem, AM_SLICE_CORE_DISABLE(ci),
			    regs->am_slice_core_disable[ci]);
}

struct panthor_assign *panthor_assign_init(struct platform_device *pdev)
{
	struct panthor_assign *assign;
	struct device *dev = &pdev->dev;
	struct resource *res;
	void __iomem *iomem;
	int ret;

	assign = devm_kzalloc(dev, sizeof(*assign), GFP_KERNEL);
	if (!assign)
		return ERR_PTR(-ENOMEM);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (!res) {
		dev_err(dev, "Invalid I/O resource");
		return ERR_PTR(-EINVAL);
	}

	iomem = devm_ioremap(dev, res->start, resource_size(res));
	if (!iomem) {
		dev_err(dev, "Failed to ioremap resource %s", res->name);
		return ERR_PTR(-ENOMEM);
	}

	ret = panthor_am_discover_init(&assign->props, iomem);
	if (ret) {
		dev_err(dev, "Invalid AM_ID for %s @ 0x%llx", res->name, res->start);
		return ERR_PTR(ret);
	}

	assign->dev = dev;
	assign->iomem = iomem;

	/* Read and store device-tree configurations */
	ret = panthor_assign_device_tree_init(assign);
	if (ret)
		return ERR_PTR(ret);

	panthor_assign_hw_init(assign);

	return assign;
}

void panthor_assign_hw_init(struct panthor_assign *assign)
{
	if (!assign)
		return;

	print_config(assign, &assign->dt_config);

	/* Apply device-tree configurations */
	assign_regs_apply(assign, &assign->dt_config);
}

void panthor_assign_regs_save(struct panthor_assign *assign)
{
	struct panthor_assign_regs *regs;
	u8 slice_count;

	if (!assign)
		return;

	regs = &assign->regs;
	slice_count = AM_UNIT_FEATURES_SLICES(assign->props.am_unit_features);

	regs->am_resource_group_bus = gpu_read(assign->iomem, AM_RESOURCE_GROUP_BUS);
	regs->am_partition_resource_group = gpu_read(assign->iomem, AM_PARTITION_RESOURCE_GROUP);
	regs->am_slice_resource_group = gpu_read(assign->iomem, AM_SLICE_RESOURCE_GROUP);

	gpu_read128(assign->iomem, AM_AW_RESOURCE_GROUP, regs->am_aw_resource_group);

	for (int ci = 0; ci < slice_count; ci++)
		regs->am_slice_core_disable[ci] =
			gpu_read64(assign->iomem, AM_SLICE_CORE_DISABLE(ci));
}

void panthor_assign_regs_restore(struct panthor_assign *assign)
{
	if (!assign)
		return;

	assign_regs_apply(assign, &assign->regs);
}
