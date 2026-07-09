/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

/*
 * SysFS handling for the Mali reference arbiter
 */

#ifndef _PANTHOR_ARBITER_SYSFS_H_
#define _PANTHOR_ARBITER_SYSFS_H_

#include <linux/types.h>

struct panthor_arb;
struct panthor_arb_sysfs;

/**
 * panthor_arb_sysfs_create_root() - Creates the root for an Arbiter SysFS
 *                                directory
 * @arb: Arbiter data
 * @dev: Owning Resource Group device
 * @get_slice_assignment: Callback to return the slice assignment per partition
 * @set_slice_assignment: Callback to set the slice assignment for a partititon
 * @get_aw_assignment: Callback to return the AW assignment for a partition
 * @set_aw_assignment: Callback to set the AW assignment for a partititon
 *
 * Return: Pointer to the created SysFS entry, or NULL if creation failed
 */
struct panthor_arb_sysfs *panthor_arb_sysfs_create_root(
	struct panthor_arb *arb, struct device *dev,
	int (*get_slice_assignment)(struct panthor_arb *arb, u8 partition_index, u32 *buf),
	int (*set_slice_assignment)(struct panthor_arb *arb, u8 partition_index, u32 slices,
				    u32 *old_slices),
	int (*get_aw_assignment)(struct panthor_arb *arb, u8 partition_index, u32 *buf),
	int (*set_aw_assignment)(struct panthor_arb *arb, u8 partition_index, u32 access_windows,
				 u32 *old_access_windows));

/**
 * panthor_arb_sysfs_destroy_root() - Destroy the root for an Arbiter SysFS
 * @root: arbiter SysFS root to destroy
 *
 */
void panthor_arb_sysfs_destroy_root(struct panthor_arb_sysfs *root);

/**
 * panthor_arb_sysfs_add_slice() - Adds a slice entry to an Arbiter SysFS root
 * @data: Arbiter SysFS data
 * @index: Slice index
 * @dev: Resource Group device
 *
 * Return: Error code
 */
int panthor_arb_sysfs_add_slice(struct panthor_arb_sysfs *data, u8 index, struct device *dev);

/**
 * panthor_arb_sysfs_add_partition() - Adds a partition entry to an Arbiter SysFS
 *                                  root
 * @data: Arbiter SysFS data
 * @index: Partition index
 * @dev: Resource Group device
 * @has_slice: Flag if current GPU has slice control or not
 * @slices: Initial slice assignment
 *
 * Return: Error code
 */
int panthor_arb_sysfs_add_partition(struct panthor_arb_sysfs *data, u8 index, struct device *dev,
				 bool has_slice, u32 slices);

/**
 * panthor_arb_sysfs_free() - Free the SysFS entries
 * @data: Arbiter SysFS data
 *
 * Return: Error code
 *
 * This should be called when the arbiter module is unloaded.
 */
void panthor_arb_sysfs_free(struct panthor_arb_sysfs *data);

#endif /* _PANTHOR_ARBITER_SYSFS_H_ */
