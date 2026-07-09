/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_ARBITRATION_H__
#define __PANTHOR_ARBITRATION_H__

#include <linux/types.h>

struct panthor_arbiter;

enum panthor_vm_state {
	PANTHOR_VM_STATE_STOPPED = 0,
	PANTHOR_VM_STATE_REQUEST,
	PANTHOR_VM_STATE_ACTIVE,
	PANTHOR_VM_STATE_STOPPING,
	PANTHOR_VM_STATE_STOPPED_PENDING,
};

bool panthor_arbitration_yield_now_enabled(void);

void panthor_arbitration_gpu_stopped(u32 aw_id, struct panthor_arbiter *arb);

void panthor_arbitration_gpu_request(u32 aw_id, struct panthor_arbiter *arb);

void panthor_arbitration_gpu_granted(u32 aw_id, struct panthor_arbiter *arb);

#endif /* __PANTHOR_ARBITRATION_H__ */
