/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 ARM Limited. All rights reserved. */

#ifndef _TRACE_PANTHOR_POWER
#define _TRACE_PANTHOR_POWER
#endif

/* In case of ddk_module, kernel base has to be overridden */
#ifndef PANTHOR_TRACE_BASE
#define PANTHOR_TRACE_BASE ../../drivers/gpu/drm/panthor
#endif

#undef TRACE_SYSTEM
#define TRACE_SYSTEM power
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE panthor_trace_power
#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH PANTHOR_TRACE_BASE

#if !defined(_TRACE_PANTHOR_POWER_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_PANTHOR_POWER_H

#include <linux/tracepoint.h>

/**
 * DOC: Panthor Android tracepoints
 * ==================================
 *
 * NOTE: Traces are stable.
 *
 * These tracepoints are used by Android Perfetto or similar tracing tools.
 */
/**
 * DOC: gpu_frequency - Reports the GPU frequency in GPU clock domains.
 *
 * This event should be emitted whenever there's a GPU frequency change happens,
 * or a GPU goes from idle state to active state, or vice versa.
 *
 * When the GPU goes from idle state to active state, this event should report
 * the GPU frequency of the active state. When the GPU goes from active state to
 * idle state, this event should report a zero frequency value.
 *
 * - ``frequency``:  New frequency (in KHz)
 * - ``gpu_id``: Id for each GPU clock domain
 */
TRACE_EVENT(gpu_frequency,

	TP_PROTO(unsigned int frequency, unsigned int gpu_id),

	TP_ARGS(frequency, gpu_id),

	TP_STRUCT__entry(
		__field(unsigned int, frequency)
		__field(unsigned int, gpu_id)
	),

	TP_fast_assign(
		__entry->frequency = frequency;
		__entry->gpu_id = gpu_id;
	),

	TP_printk("frequency=%u gpu_id=%u",
		__entry->frequency, __entry->gpu_id)
);


int panthor_fw_power_gpu_work_period_enable(void);
void panthor_fw_power_gpu_work_period_disable(void);

/**
 * DOC: gpu_work_period - Reports GPU work period metrics
 *
 * - ``gpu_id``: Unique GPU Identifier
 * - ``uid``: UID of an application
 * - ``start_time_ns``: Start time of a GPU work period in nanoseconds
 * - ``end_time_ns``: End time of a GPU work period in nanoseconds
 * - ``total_active_duration_ns``: Total amount of time the GPU was running GPU
 *                                 work for given UID during the GPU work period,
 *                                 in nanoseconds. This duration does not
 *                                 double-account parallel GPU work for the
 *                                 same UID.
 */
TRACE_EVENT_FN(
	gpu_work_period,

	TP_PROTO(
		u32 gpu_id,
		u32 uid,
		u64 start_time_ns,
		u64 end_time_ns,
		u64 total_active_duration_ns
	),

	TP_ARGS(gpu_id, uid, start_time_ns, end_time_ns, total_active_duration_ns),

	TP_STRUCT__entry(
		__field(u32, gpu_id)
		__field(u32, uid)
		__field(u64, start_time_ns)
		__field(u64, end_time_ns)
		__field(u64, total_active_duration_ns)
	),

	TP_fast_assign(
		__entry->gpu_id = gpu_id;
		__entry->uid = uid;
		__entry->start_time_ns = start_time_ns;
		__entry->end_time_ns = end_time_ns;
		__entry->total_active_duration_ns = total_active_duration_ns;
	),

	TP_printk(
		"gpu_id=%u uid=%u start_time_ns=%llu end_time_ns=%llu total_active_duration_ns=%llu",
		__entry->gpu_id,
		__entry->uid,
		__entry->start_time_ns,
		__entry->end_time_ns,
		__entry->total_active_duration_ns
	),
	panthor_fw_power_gpu_work_period_enable,
	panthor_fw_power_gpu_work_period_disable
);

#endif /* _TRACE_PANTHOR_POWER_H */

#include <trace/define_trace.h>
