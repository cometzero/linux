/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_DRV_H__
#define __PANTHOR_DRV_H__

#include <linux/list.h>
#include <linux/mutex.h>

extern struct mutex panthor_global_device_mutex;
extern struct list_head panthor_global_device_list;

#endif
