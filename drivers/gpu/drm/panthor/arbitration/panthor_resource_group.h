/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_RESOURCE_GROUP_H__
#define __PANTHOR_RESOURCE_GROUP_H__

#include <linux/types.h>

struct panthor_arbiter;
struct panthor_subsystem;
struct resource_group_ops;

enum rg_aw_state {
	HANDSHAKE_INIT,
	HANDSHAKE_IN_PROGRESS,
	HANDSHAKE_DONE,
	HANDSHAKE_FAILED,
};


int panthor_resource_group_init(struct panthor_subsystem *s);

void panthor_resource_group_set_arbiter(struct panthor_subsystem *s, struct panthor_arbiter *arb);

struct resource_group_ops *panthor_resource_group_get_rg_ops(struct panthor_subsystem *s);

u32 panthor_resource_group_get_aw_mask(struct panthor_subsystem *s);

u32 panthor_resource_group_get_partition_mask(struct panthor_subsystem *s);

u32 panthor_resource_group_get_slice_mask(struct panthor_subsystem *s);
u8 panthor_resource_group_get_slice_shader_count(struct panthor_subsystem *s, u32 slice_idx);

u8 panthor_resource_group_get_slice_nx_count(struct panthor_subsystem *s, u32 slice_idx);

u8 panthor_resource_group_get_slice_stride(struct panthor_subsystem *s);
void panthor_resource_group_send_gpu_stop(struct panthor_subsystem *s, u32 aw_id);

#endif /* __PANTHOR_RESOURCE_GROUP_H__ */
