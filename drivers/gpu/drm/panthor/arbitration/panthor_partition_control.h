/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_PARTITION_CONTROL_H__
#define __PANTHOR_PARTITION_CONTROL_H__

#include <linux/types.h>

struct panthor_arbiter;
struct panthor_subsystem;
struct part_cfg_ops;
struct repartition_ops;
struct vm_assign_ops;

#define AM_PARTITION_COMMAND			0x100
#define   SET_COMMAND(x)			FIELD_PREP(GENMASK(7, 0), x)
#define   GET_COMMAND(x)			FIELD_GET(GENMASK(7, 0), x)
#define     CMD_NOP				0x0
#define     CMD_YIELD_IDLE			0x10
#define     CMD_YIELD_NOW			0x11
#define     CMD_CLOSE_WINDOW			0x20
#define     CMD_OPEN_WINDOW			0x21
#define     CREATE_PARTITION			0x30
#define     DEALLOCATE_PARTITION		0x31
#define     RECOVER_PARTITION			0x32
#define   SET_WINDOW(x)				FIELD_PREP(GENMASK(11, 8), x)
#define   SET_SLICES(x)				FIELD_PREP(GENMASK(23, 16), x)


int panthor_partition_control_init(struct panthor_subsystem *s);

void panthor_partition_control_set_arbiter(struct panthor_subsystem *s,
					   struct panthor_arbiter *arb);

struct vm_assign_ops *panthor_partition_control_get_assign_ops(struct panthor_subsystem *s);

struct repartition_ops *panthor_partition_control_get_repart_ops(struct panthor_subsystem *s);

#endif /* __PANTHOR_PARTITION_CONTROL_H__ */
