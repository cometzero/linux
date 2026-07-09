// SPDX-License-Identifier: GPL-2.0 OR MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/atomic.h>
#include <linux/mutex.h>

#include "panthor_drv.h"
#include "panthor_fw.h"
#include "panthor_hw.h"

#include "panthor_gpu_metrics.h"

#define CREATE_TRACE_POINTS
#include "panthor_trace_defs.h"
#include "panthor_trace_power.h"

int panthor_fw_trace_reg_mask(u32 mask)
{
	struct list_head *pos;

	guard(mutex)(&panthor_global_device_mutex);

	list_for_each(pos, &panthor_global_device_list) {
		struct panthor_device *ptdev = container_of(pos, struct panthor_device,
							    device_list);
		panthor_fw_set_trace_mask(ptdev, mask);
		panthor_fw_enable_trace(ptdev);
	}
	return 0;
}

void panthor_fw_trace_unreg_mask(u32 mask)
{
	struct list_head *pos;

	guard(mutex)(&panthor_global_device_mutex);

	list_for_each(pos, &panthor_global_device_list) {
		struct panthor_device *ptdev = container_of(pos, struct panthor_device,
							    device_list);
		panthor_fw_unset_trace_mask(ptdev, mask);
		if (!panthor_fw_trace_is_active(ptdev))
			panthor_fw_disable_trace(ptdev);
	}
}

int panthor_fw_power_gpu_work_period_enable(void)
{
	struct list_head *pos;

	guard(mutex)(&panthor_global_device_mutex);
	list_for_each(pos, &panthor_global_device_list) {
		struct panthor_device *ptdev = container_of(pos, struct panthor_device,
							    device_list);

		panthor_gpu_metrics_enable(ptdev);
	}
	return 0;
}

void panthor_fw_power_gpu_work_period_disable(void)
{
	struct list_head *pos;

	guard(mutex)(&panthor_global_device_mutex);
	list_for_each(pos, &panthor_global_device_list) {
		struct panthor_device *ptdev = container_of(pos, struct panthor_device,
							    device_list);

		panthor_gpu_metrics_disable(ptdev);
	}
}
