// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

/*
 * SysFS handling for the Mali reference arbiter
 */
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/version.h>

#include "panthor_arbiter.h"
#include "panthor_arbiter_sysfs.h"

/* Maximum dynamic entry name size */
#define PANTHOR_ARB_NAMESIZE 16

#define index_of(ptr, container) ((size_t)((ptr) - (container)))

struct panthor_arb_sysfs_slice_entry {
	struct panthor_arb_sysfs *root;
	struct kobject kobj;
	struct device *dev;
};

struct panthor_arb_sysfs_partition_entry {
	struct panthor_arb_sysfs *root;
	struct kobject kobj;
	struct device *dev;
	struct kobject *slices_kobj;
};

struct panthor_arb_sysfs {
	struct panthor_arb *arb;
	struct device *dev;

	int (*get_slice_assignment)(struct panthor_arb *arb, u8 partition_index, u32 *buf);
	int (*set_slice_assignment)(struct panthor_arb *arb, u8 partition_index, u32 slices,
				    u32 *old_slices);
	int (*get_aw_assignment)(struct panthor_arb *arb, u8 partition_index, u32 *buf);
	int (*set_aw_assignment)(struct panthor_arb *arb, u8 partition_index, u32 access_windows,
				 u32 *old_access_windows);

	char name[PANTHOR_ARB_NAMESIZE];
	struct kobject *kobj;
	struct kobject *slices_kobj;
	struct kobject *partitions_kobj;

	struct attribute_group partitioning_attr_group;

	struct panthor_arb_sysfs_slice_entry slices[PANTHOR_AM_SLICES_COUNT];
	struct panthor_arb_sysfs_partition_entry partitions[PANTHOR_AM_PARTITION_COUNT];
};

struct panthor_arb_sysfs_entry_attr {
	struct attribute attr;
	ssize_t (*show)(struct kobject *kobj, char *buf);
	ssize_t (*store)(struct kobject *kobj, const char *buf, size_t size);
};

static int panthor_arb_sysfs_get_slice_shaders(struct device *dev, u8 slice_idx, u8 *cores)
{
	struct resource_group_ops *rg_ops = dev_get_drvdata(dev);

	if (!rg_ops || !rg_ops->get_slice_shader_count)
		return -ENODEV;

	return rg_ops->get_slice_shader_count(dev, slice_idx, cores);
}

static int panthor_arb_sysfs_get_slice_nx(struct device *dev, u8 slice_idx, u8 *nx)
{
	struct resource_group_ops *rg_ops = dev_get_drvdata(dev);

	if (!rg_ops || !rg_ops->get_slice_nx_count)
		return -ENODEV;

	return rg_ops->get_slice_nx_count(dev, slice_idx, nx);
}

typedef int (*panthor_arb_sysfs_get_mask_fn)(struct device *dev, u32 *mask);

static ssize_t panthor_arb_sysfs_show_mask(struct device *dev, char *buf,
					   panthor_arb_sysfs_get_mask_fn get_mask)
{
	u32 mask = 0;
	int err;

	if (!get_mask)
		return -ENODEV;

	err = get_mask(dev, &mask);
	if (err)
		return err;

	return sysfs_emit(buf, "0x%X\n", mask);
}

static ssize_t partitions_mask_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct resource_group_ops *rg_ops = dev_get_drvdata(dev);

	if (!rg_ops)
		return -ENODEV;

	return panthor_arb_sysfs_show_mask(dev, buf, rg_ops->get_partition_mask);
}

static ssize_t access_windows_mask_show(struct device *dev, struct device_attribute *attr,
					char *buf)
{
	struct resource_group_ops *rg_ops = dev_get_drvdata(dev);

	if (!rg_ops)
		return -ENODEV;

	return panthor_arb_sysfs_show_mask(dev, buf, rg_ops->get_aw_mask);
}

static ssize_t slices_mask_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct resource_group_ops *rg_ops = dev_get_drvdata(dev);

	if (!rg_ops)
		return -ENODEV;

	return panthor_arb_sysfs_show_mask(dev, buf, rg_ops->get_slice_mask);
}

static DEVICE_ATTR_RO(partitions_mask);
static DEVICE_ATTR_RO(access_windows_mask);
static DEVICE_ATTR_RO(slices_mask);

static struct attribute *panthor_arb_sysfs_partitioning_attrs[] = {
	&dev_attr_partitions_mask.attr,
	&dev_attr_access_windows_mask.attr,
	&dev_attr_slices_mask.attr,
	NULL,
};

static int panthor_arb_sysfs_create_partitioning_attrs(struct panthor_arb_sysfs *root)
{
	int err;

	root->partitioning_attr_group.attrs = panthor_arb_sysfs_partitioning_attrs;

	err = sysfs_create_group(&root->dev->kobj, &root->partitioning_attr_group);
	if (err) {
		root->partitioning_attr_group.attrs = NULL;
		return err;
	}

	return 0;
}

static void panthor_arb_sysfs_destroy_partitioning_attrs(struct panthor_arb_sysfs *root)
{
	if (!root->partitioning_attr_group.attrs)
		return;

	sysfs_remove_group(&root->dev->kobj, &root->partitioning_attr_group);
	root->partitioning_attr_group.attrs = NULL;
}

static bool panthor_arb_sysfs_has_partitioning_attrs(struct device *dev)
{
	struct resource_group_ops *rg_ops = dev_get_drvdata(dev);

	return rg_ops && rg_ops->get_slice_shader_count && rg_ops->get_slice_nx_count;
}

static int get_slice_partition(struct panthor_arb_sysfs_slice_entry *entry)
{
	int i;
	u32 slices = 0;
	const size_t slice = index_of(entry, entry->root->slices);

	for (i = 0; i < PANTHOR_AM_PARTITION_COUNT; ++i) {
		if (entry->root->get_slice_assignment(entry->root->arb, i, &slices))
			return -1;

		if (slices & (1 << slice))
			break;
	}

	/* It is valid for a slice to not be assigned to any partition */
	if (i == PANTHOR_AM_PARTITION_COUNT)
		i = -1;

	return i;
}

static ssize_t panthor_arb_sysfs_entry_attr_show(struct kobject *kobj, struct attribute *attr,
					      char *buf)
{
	int ret = -EIO;
	struct panthor_arb_sysfs_entry_attr *eattr =
		container_of(attr, struct panthor_arb_sysfs_entry_attr, attr);

	if (eattr->show)
		ret = eattr->show(kobj, buf);

	return ret;
}

static ssize_t panthor_arb_sysfs_entry_attr_store(struct kobject *kobj, struct attribute *attr,
					       const char *buf, size_t size)
{
	int ret = -EIO;
	struct panthor_arb_sysfs_entry_attr *eattr =
		container_of(attr, struct panthor_arb_sysfs_entry_attr, attr);

	if (eattr->store)
		ret = eattr->store(kobj, buf, size);

	return ret;
}

static const struct sysfs_ops panthor_arb_sysfs_entry_ops = {
	.show = panthor_arb_sysfs_entry_attr_show,
	.store = panthor_arb_sysfs_entry_attr_store,
};

static void panthor_arb_sysfs_slice_entry_release(struct kobject *kobj)
{
	struct panthor_arb_sysfs_slice_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_slice_entry, kobj);
	entry->root = NULL;
}

static void panthor_arb_sysfs_partition_entry_release(struct kobject *kobj)
{
	struct panthor_arb_sysfs_partition_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_partition_entry, kobj);
	entry->root = NULL;
	entry->dev = NULL;
	entry->slices_kobj = NULL;
}

/* Slice entries */
static ssize_t slice_shader_count_show(struct kobject *kobj, char *buf)
{
	u8 cores;
	int slice_ind = 0;
	int err;
	struct panthor_arb_sysfs_slice_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_slice_entry, kobj);

	slice_ind = index_of(entry, entry->root->slices);

	err = panthor_arb_sysfs_get_slice_shaders(entry->dev, slice_ind, &cores);
	if (err)
		return err;

	return sysfs_emit(buf, "%u\n", cores);
}

static ssize_t slice_nx_count_show(struct kobject *kobj, char *buf)
{
	u8 nx;
	int slice_ind = 0;
	int err;
	struct panthor_arb_sysfs_slice_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_slice_entry, kobj);

	slice_ind = index_of(entry, entry->root->slices);

	err = panthor_arb_sysfs_get_slice_nx(entry->dev, slice_ind, &nx);
	if (err)
		return err;

	return sysfs_emit(buf, "%u\n", nx);
}

static ssize_t slice_partition_show(struct kobject *kobj, char *buf)
{
	struct panthor_arb_sysfs_slice_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_slice_entry, kobj);
	return sysfs_emit(buf, "%d\n", get_slice_partition(entry));
}

static struct panthor_arb_sysfs_entry_attr slice_shader_count_attr =
	__ATTR(shader_count, 0444, slice_shader_count_show, NULL);
static struct panthor_arb_sysfs_entry_attr slice_nx_count_attr =
	__ATTR(nx_count, 0444, slice_nx_count_show, NULL);
static struct panthor_arb_sysfs_entry_attr slice_partition_attr =
	__ATTR(partition, 0444, slice_partition_show, NULL);

static struct attribute *panthor_arb_sysfs_slice_attrs[] = {
	&slice_shader_count_attr.attr,
	&slice_nx_count_attr.attr,
	&slice_partition_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(panthor_arb_sysfs_slice);

static const struct kobj_type panthor_arb_slice_ktype = {
	.sysfs_ops = &panthor_arb_sysfs_entry_ops,
	.default_groups = panthor_arb_sysfs_slice_groups,
	.release = panthor_arb_sysfs_slice_entry_release,
};

/* Partition entries */
static void
update_slice_links(struct panthor_arb_sysfs_partition_entry *entry, u32 old_slices, u32 slices)
{
	u32 slice_idx;

	if (WARN_ONCE(!entry->slices_kobj, "partition slices sysfs entry is missing\n"))
		return;

	/* Update the sysfs symlinks as necessary */
	for (slice_idx = 0; slice_idx < PANTHOR_AM_SLICES_COUNT; ++slice_idx) {
		struct kobject *slice_kobj = &entry->root->slices[slice_idx].kobj;

		if ((old_slices & BIT(slice_idx)) && !(slices & BIT(slice_idx))) {
			/* Remove unused */
			sysfs_remove_link(entry->slices_kobj, slice_kobj->name);
		} else if (!(old_slices & BIT(slice_idx)) && (slices & BIT(slice_idx))) {
			/* Add new */
			if (sysfs_create_link(entry->slices_kobj, slice_kobj, slice_kobj->name))
				dev_dbg(entry->root->dev, "Cannot create slice.%u SysFS link\n",
					slice_idx);
		}
	}
}

static ssize_t partition_assigned_slices_show(struct kobject *kobj, char *buf)
{
	u32 slices = 0;
	struct panthor_arb_sysfs_partition_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_partition_entry, kobj);
	const size_t p = index_of(entry, entry->root->partitions);
	const int err = entry->root->get_slice_assignment(entry->root->arb, p, &slices);

	if (err)
		return err;

	return sysfs_emit(buf, "0x%X\n", slices);
}

static ssize_t partition_assigned_slices_store(struct kobject *kobj, const char *buf,
					       size_t size)
{
	struct panthor_arb_sysfs_partition_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_partition_entry, kobj);
	const size_t p = index_of(entry, entry->root->partitions);
	u32 old_slices = 0, slices = 0;
	int err;

	err = kstrtouint(buf, 0, &slices);
	if (err) {
		dev_dbg(entry->root->dev, "Failed to parse input\n");
		return err;
	}

	err = entry->root->set_slice_assignment(entry->root->arb, p, slices, &old_slices);
	if (err)
		return err;

	update_slice_links(entry, old_slices, slices);

	return size;
}

static ssize_t partition_assigned_aws_show(struct kobject *kobj, char *buf)
{
	struct panthor_arb_sysfs_partition_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_partition_entry, kobj);
	const size_t p = index_of(entry, entry->root->partitions);
	u32 aws = 0;

	if (entry->root->get_aw_assignment(entry->root->arb, p, &aws))
		return sysfs_emit(buf, "0x0\n");

	return sysfs_emit(buf, "0x%X\n", aws);
}

static ssize_t partition_assigned_aws_store(struct kobject *kobj, const char *buf, size_t size)
{
	struct panthor_arb_sysfs_partition_entry *entry =
		container_of(kobj, struct panthor_arb_sysfs_partition_entry, kobj);
	const size_t p = index_of(entry, entry->root->partitions);
	u32 old_aws = 0, aws = 0;
	int err;

	err = kstrtouint(buf, 0, &aws);
	if (err) {
		dev_dbg(entry->root->dev, "Failed to parse input\n");
		return err;
	}

	err = entry->root->set_aw_assignment(entry->root->arb, p, aws, &old_aws);
	if (err)
		return err;

	return size;
}

static struct panthor_arb_sysfs_entry_attr partition_slices_attr =
	__ATTR(assigned_slices, 0664, partition_assigned_slices_show,
	       partition_assigned_slices_store);
static struct panthor_arb_sysfs_entry_attr partition_assigned_aws = __ATTR(
	assigned_access_windows, 0664, partition_assigned_aws_show, partition_assigned_aws_store);

static struct attribute *panthor_arb_sysfs_partition_attrs[] = {
	&partition_slices_attr.attr,
	&partition_assigned_aws.attr,
	NULL,
};

static struct attribute *panthor_arb_sysfs_partition_no_slices_attrs[] = {
	&partition_assigned_aws.attr, NULL
};

ATTRIBUTE_GROUPS(panthor_arb_sysfs_partition);
ATTRIBUTE_GROUPS(panthor_arb_sysfs_partition_no_slices);

static const struct kobj_type panthor_arb_partition_ktype = {
	.sysfs_ops = &panthor_arb_sysfs_entry_ops,
	.default_groups = panthor_arb_sysfs_partition_groups,
	.release = panthor_arb_sysfs_partition_entry_release,
};

static const struct kobj_type panthor_arb_partition_ktype_no_slices = {
	.sysfs_ops = &panthor_arb_sysfs_entry_ops,
	.default_groups = panthor_arb_sysfs_partition_no_slices_groups,
	.release = panthor_arb_sysfs_partition_entry_release,
};

struct panthor_arb_sysfs *
panthor_arb_sysfs_create_root(struct panthor_arb *arb, struct device *dev,
			   int (*get_slice_assignment)(struct panthor_arb *, u8, u32 *),
			   int (*set_slice_assignment)(struct panthor_arb *, u8, u32, u32 *),
			   int (*get_aw_assignment)(struct panthor_arb *, u8, u32 *),
			   int (*set_aw_assignment)(struct panthor_arb *, u8, u32, u32 *))
{
	struct panthor_arb_sysfs *root;

	root = kzalloc(sizeof(struct panthor_arb_sysfs), GFP_KERNEL);
	if (!root)
		return NULL;

	root->arb = arb;
	root->dev = dev;
	root->get_slice_assignment = get_slice_assignment;
	root->set_slice_assignment = set_slice_assignment;
	root->get_aw_assignment = get_aw_assignment;
	root->set_aw_assignment = set_aw_assignment;

	/* Create the root */
	scnprintf(root->name, PANTHOR_ARB_NAMESIZE, "arbiter");
	root->kobj = &dev->kobj;

	/* Create the subfolders */
	root->slices_kobj = kobject_create_and_add("slices", root->kobj);
	if (!root->slices_kobj) {
		dev_dbg(dev, "Failed to allocate sysfs slice root\n");
		goto clean_up_root;
	}
	root->partitions_kobj = kobject_create_and_add("partitions", root->kobj);
	if (!root->partitions_kobj) {
		dev_dbg(dev, "Failed to allocate sysfs partitions root\n");
		goto clean_up_slices;
	}

	if (panthor_arb_sysfs_has_partitioning_attrs(dev)) {
		int err = panthor_arb_sysfs_create_partitioning_attrs(root);

		if (err) {
			dev_dbg(dev, "Failed to create sysfs partitioning attrs: %d\n", err);
			goto clean_up_partitions;
		}
	}

	return root;

clean_up_partitions:
	kobject_put(root->partitions_kobj);
clean_up_slices:
	if (root->slices_kobj)
		kobject_put(root->slices_kobj);
clean_up_root:
	kfree(root);
	return NULL;
}

void panthor_arb_sysfs_destroy_root(struct panthor_arb_sysfs *root)
{
	if (!root)
		return;

	panthor_arb_sysfs_destroy_partitioning_attrs(root);
	if (root->partitions_kobj)
		kobject_put(root->partitions_kobj);
	if (root->slices_kobj)
		kobject_put(root->slices_kobj);

	kfree(root);
}

int panthor_arb_sysfs_add_slice(struct panthor_arb_sysfs *data, u8 index, struct device *dev)
{
	struct panthor_arb_sysfs_slice_entry *entry;
	int err;

	if (!data || (index >= PANTHOR_AM_SLICES_COUNT) || !dev || data->slices[index].dev)
		return -EINVAL;

	/* Create the slice group */
	entry = &(data->slices[index]);
	entry->root = data;
	entry->dev = dev;
	err = kobject_init_and_add(&entry->kobj, &panthor_arb_slice_ktype, data->slices_kobj,
				   "slice.%u", index);
	if (err) {
		dev_dbg(data->dev, "Failed to init slice.%u sysfs entry: %d", index, err);
		goto clean_up;
	}

	return 0;

clean_up:
	kobject_put(&entry->kobj);
	return err;
}

int panthor_arb_sysfs_add_partition(struct panthor_arb_sysfs *data, u8 index, struct device *dev,
				 bool has_slice, u32 slices)
{
	struct panthor_arb_sysfs_partition_entry *entry;
	int err;

	if (!data || (index >= PANTHOR_AM_PARTITION_COUNT) || !dev || data->partitions[index].dev)
		return -EINVAL;

	dev_dbg(data->dev, "Adding sysfs partition.%u to %s (slices = %d)", index,
		data->kobj->parent->name, has_slice);

	/* Create the partition group */
	entry = &(data->partitions[index]);
	entry->root = data;
	entry->dev = dev;
	if (has_slice)
		err = kobject_init_and_add(&entry->kobj, &panthor_arb_partition_ktype,
					   data->partitions_kobj, "partition.%u", index);
	else
		err = kobject_init_and_add(&entry->kobj, &panthor_arb_partition_ktype_no_slices,
					   data->partitions_kobj, "partition.%u", index);

	if (err) {
		dev_dbg(data->dev, "Failed to init partition.%u sysfs entry: %d", index, err);
		goto clean_up;
	}

	if (has_slice) {
		entry->slices_kobj = kobject_create_and_add("slices", &entry->kobj);
		if (!entry->slices_kobj) {
			dev_dbg(data->dev, "Failed to init partition.%u/slices sysfs entry\n",
				index);
			err = -ENOMEM;
			goto clean_up;
		}

		update_slice_links(entry, 0, slices);
	} else {
		entry->slices_kobj = NULL;
	}

	return 0;

clean_up:
	if (entry->slices_kobj)
		kobject_put(entry->slices_kobj);
	kobject_put(&entry->kobj);
	return err;
}

void panthor_arb_sysfs_free(struct panthor_arb_sysfs *data)
{
	int i;

	if (WARN_ON(!data))
		return;

	for (i = 0; i < PANTHOR_AM_SLICES_COUNT; ++i) {
		if (data->slices[i].root)
			kobject_put(&(data->slices[i].kobj));
	}

	for (i = 0; i < PANTHOR_AM_PARTITION_COUNT; ++i) {
		if (!data->partitions[i].root)
			continue;

		if (data->partitions[i].slices_kobj)
			kobject_put(data->partitions[i].slices_kobj);
		kobject_put(&(data->partitions[i].kobj));
	}

	panthor_arb_sysfs_destroy_root(data);
}
