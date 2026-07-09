/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_ARBITRATION_INTERNAL_H__
#define __PANTHOR_ARBITRATION_INTERNAL_H__

#include <linux/types.h>

#define MAX_PARTITIONS 4U
#define MAX_RESOURCE_GROUPS 4U

struct resource;

struct panthor_arbitration {
	struct device *dev;

	struct list_head subsystem_list;
	struct list_head arbiter_list;

	struct panthor_subsystem *partitions[MAX_PARTITIONS];
	struct panthor_subsystem *resource_groups[MAX_RESOURCE_GROUPS];
};

struct device *arbitration_child_device_create(struct panthor_arbitration *adev,
					       const char *name, int idx);

void arbitration_child_device_destroy(struct device *dev);

int arbiter_instances_init(struct panthor_arbitration *adev);

void arbiter_instances_term(struct panthor_arbitration *adev);

int arbiter_instances_suspend(struct panthor_arbitration *adev);

int arbiter_instances_resume(struct panthor_arbitration *adev);

#endif /* __PANTHOR_ARBITRATION_CORE_H__ */
