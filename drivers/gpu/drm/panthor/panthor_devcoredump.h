/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2026 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_DEVCOREDUMP_H__
#define __PANTHOR_DEVCOREDUMP_H__

#include "panthor_device.h"
#include "panthor_mmu.h"

struct panthor_device;
struct drm_printer;

/**
 * struct panthor_dev_snapshot - device state snapshot for devcoredump
 */
struct panthor_dev_snapshot {
	/** @ptdev: Device. */
	struct panthor_device *ptdev;

	/** @snapshot_time: Real time of snapshot. */
	ktime_t snapshot_time;

	/** @boot_time: Monotonic time since boot at snapshot. */
	ktime_t boot_time;

	/** @reset_info: Reason/origin of reset. */
	struct panthor_reset_info reset_info;

	/** @mmu: Memory management state. */
	struct panthor_mmu_snapshot mmu;
};

void panthor_dev_coredump(struct panthor_device *ptdev);
void panthor_dev_coredump_puts(struct drm_printer *printer, const void *data);
void panthor_dev_coredump_print_buffer(struct drm_printer *printer, const void *data, size_t size);

#endif
