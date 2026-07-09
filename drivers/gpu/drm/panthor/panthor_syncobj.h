/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_SYNCOBJ_H__
#define __PANTHOR_SYNCOBJ_H__

#define PANTHOR_SYNCOBJ32_SIZE 8
#define PANTHOR_SYNCOBJ64_SIZE 16

struct panthor_syncobj;
struct panthor_vm;

struct panthor_syncobj_dump_info {
	u64 bo_offset;
	bool sync64;
};

struct panthor_syncobj *panthor_syncobj_create(struct panthor_device *ptdev,
					       struct panthor_vm *vm, u64 gpu_va,
					       bool sync64);
void panthor_syncobj_release(struct panthor_syncobj *syncobj);

u64 panthor_syncobj_get_value(struct panthor_syncobj *syncobj);
u32 panthor_syncobj_get_error(struct panthor_syncobj *syncobj);
void panthor_syncobj_get_dump_info(struct panthor_syncobj *syncobj,
					   struct panthor_syncobj_dump_info *info);

void panthor_syncobj_signal(struct panthor_syncobj *syncobj, u64 value);
void panthor_syncobj_signal_with_error(struct panthor_syncobj *syncobj, u64 value, u32 error);

u64 panthor_syncobj_ptr64_get_value(void *syncobj_ptr);
void panthor_syncobj_ptr64_signal_with_error(void *syncobj_ptr, u64 value, u32 error);

#endif
