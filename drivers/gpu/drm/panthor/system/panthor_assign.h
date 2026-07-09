/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_ASSIGN_H__
#define __PANTHOR_ASSIGN_H__

struct platform_device;
struct panthor_assign;

struct panthor_assign *panthor_assign_init(struct platform_device *pdev);

void panthor_assign_hw_init(struct panthor_assign *assign);

void panthor_assign_regs_save(struct panthor_assign *assign);

void panthor_assign_regs_restore(struct panthor_assign *assign);

#endif /* __PANTHOR_ASSIGN_H__ */
