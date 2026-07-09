/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_GPU_METRICS_H__
#define __PANTHOR_GPU_METRICS_H__

#include "panthor_fw.h"

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>

struct panthor_device;

/* The number of GPU metric events that fit in 1kB buffer. */
#define PANTHOR_NUM_GPU_METRICS 85

/**
 * struct gpu_metrics_event - single metrics event from FW
 */
struct gpu_metrics_event {
	/** @csg_slot_act: CSG (5 bits), Activity (1 bit), Reserved (10 bits), Size (16 bits). */
	u32 csg_slot_act;
	/** @timestamp: Time of the event in GPU time rate. */
	u64 timestamp;
} __packed __aligned(4);

/**
 * struct panthor_gpu_metrics_data - raw metrics data
 */
struct panthor_gpu_metrics_data {
	/** @mutex: Mutex protecting access to all fields. */
	struct mutex mutex;

	/** @suspended: is gathering suspended? */
	bool suspended;

	/** @data: Temporary buffer where data are copied into for analysis. */
	char data[PANTHOR_NUM_GPU_METRICS * sizeof(struct gpu_metrics_event)];

	/** @off: Offset into @data where new metrics can be copied into. */
	size_t off;
};

/**
 * struct panthor_metric_info - Accumulated GPU usage information for one AID
 */
struct panthor_metric_info {
	/** @node: List entry in global list of metric_infos. */
	struct list_head node;
	/** @refcnt: Number of groups contributing to @aid. */
	u32 refcnt;
	/** @aid: Application identifier. */
	u32 aid;
	/** @active: The number of active periods. >=0 not flushed, <0 flushed */
	s32 active;
	/** @start: Time of the start of activity period. */
	u64 start;
	/** @last_start: Time of last (re)start of activitiy period. */
	u64 last_start;
	/** @last_end: Time of last stop of activity period. */
	u64 last_end;
	/** @total_time: Accumulated used GPU time. */
	u64 total_time;
};

/**
 * struct panthor_gpu_metrics_agg_data - aggregated GPU metrics data
 */
struct panthor_gpu_metrics_agg_data {
	/** @mutex: Mutex protecting access to all fields. */
	struct mutex mutex;

	/** @suspended: is aggregation suspended? */
	bool suspended;

	/** @infos: per-csg metric info */
	struct panthor_metric_info **infos;

	/** @active_infos: The number of panthor_metric_infos with active >= 0. */
	atomic_t active_infos;

	/** @infos_list: List of all panthor_metric_infos. */
	struct list_head infos_list;

	/** @last_full_check: Time of last full check. */
	ktime_t last_full_check;
};

/**
 * struct panthor_gpu_metrics - overall GPU metrics state
 */
struct panthor_gpu_metrics {
	/** @mutex: Mutex synchronizing global state changes. */
	struct mutex mutex;

	/** @task: Task struct for firmware GPU metrics handling. */
	struct task_struct *task;

	/** @data: raw gpu metrics data */
	struct panthor_gpu_metrics_data data;

	/** @agg_data: aggregated gpu metrics data */
	struct panthor_gpu_metrics_agg_data agg_data;
};

int panthor_gpu_metrics_init(struct panthor_device *ptdev);
void panthor_gpu_metrics_unplug(struct panthor_device *ptdev);

int panthor_gpu_metrics_enable(struct panthor_device *ptdev);
void panthor_gpu_metrics_disable(struct panthor_device *ptdev);

void panthor_gpu_metrics_suspend(struct panthor_device *ptdev);
void panthor_gpu_metrics_resume(struct panthor_device *ptdev);

ssize_t panthor_gpu_metrics_read(struct panthor_device *ptdev);
void panthor_gpu_metrics_reset(struct panthor_device *ptdev);

int panthor_gpu_metrics_fn(void *arg);
int panthor_gpu_metrics_kthread(struct panthor_device *ptdev);

void panthor_gpu_metrics_csg_assigned(struct panthor_device *ptdev, u32 csg_id, u32 aid);
void panthor_gpu_metrics_csg_unassigned(struct panthor_device *ptdev, u32 csg_id);

#endif
