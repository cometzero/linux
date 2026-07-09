/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#if !defined(_PANTHOR_GOVERNOR_TRACE_H_) || defined(TRACE_HEADER_MULTI_READ)
#define _PANTHOR_GOVERNOR_TRACE_H_

#undef TRACE_SYSTEM
#define TRACE_SYSTEM panthor_unstable_governor

#include <linux/tracepoint.h>

/*
 * Trace events for panthor_governor module.
 */
TRACE_EVENT(panthor_governor_generic,
	TP_PROTO(const char *dev_name, const char *msg),
	TP_ARGS(dev_name, msg),
	TP_STRUCT__entry(
		__string(dev_name, dev_name)
		__string(msg, msg)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__assign_str(msg);
	),
	TP_printk("%s: %s", __get_str(dev_name), __get_str(msg))
);

TRACE_EVENT(panthor_governor_utilization,
	TP_PROTO(struct device *dev,
		 u64 busy_time,
		 u64 total_time,
		 u64 current_freq,
		 u64 current_volt,
		 u64 current_core_mask,
		 u64 utilization),
	TP_ARGS(dev, busy_time, total_time,
		current_freq, current_volt, current_core_mask, utilization),
	TP_STRUCT__entry(
		__string(devname, dev_name(dev))
		__field(u64, busy_time)
		__field(u64, total_time)
		__field(u64, current_freq)
		__field(u64, current_volt)
		__field(u64, current_core_mask)
		__field(u64, utilization)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->busy_time = busy_time;
		__entry->total_time = total_time;
		__entry->current_freq = current_freq;
		__entry->current_volt = current_volt;
		__entry->current_core_mask = current_core_mask;
		__entry->utilization = utilization;
	),
	TP_printk("%s, busy_time_ns=%llu, total_time_ns=%llu, current_frequency_hz=%llu, current_voltage_uv=%llu, current_core_mask=0x%llx, utilization=%llu",
		  __get_str(devname),
		  __entry->busy_time, __entry->total_time, __entry->current_freq,
		  __entry->current_volt, __entry->current_core_mask, __entry->utilization)
);

TRACE_EVENT(panthor_governor_real_power,
	TP_PROTO(struct device *dev,
		 u32 power,
		 u64 freq,
		 u64 volt),
	TP_ARGS(dev, power, freq, volt),
	TP_STRUCT__entry(
		__string(devname, dev_name(dev))
		__field(u32, power)
		__field(u64, freq)
		__field(u64, volt)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->power = power;
		__entry->freq = freq;
		__entry->volt = volt;
	),
	TP_printk("%s, power_mw=%u, frequency_hz=%llu, voltage_mv=%llu",
		  __get_str(devname), __entry->power, __entry->freq, __entry->volt)
);

TRACE_EVENT(panthor_governor_temperature,
	TP_PROTO(struct device *dev, s64 temp),
	TP_ARGS(dev, temp),
	TP_STRUCT__entry(
		__string(devname, dev_name(dev))
		__field(s64, temp)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->temp = temp;
	),
	TP_printk("%s, temperature=%lld", __get_str(devname), __entry->temp)
);

TRACE_EVENT(panthor_governor_set_core_mask,
	TP_PROTO(struct device *dev, u64 core_mask),
	TP_ARGS(dev, core_mask),
	TP_STRUCT__entry(
		__string(devname, dev_name(dev))
		__field(u64, core_mask)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->core_mask = core_mask;
	),
	TP_printk("%s, core_mask=0x%llx", __get_str(devname), __entry->core_mask)
);

void panthor_governor_trace_generic(struct device *dev, const char *fmt, ...)
	__printf(2, 3);

#endif /* _PANTHOR_GOVERNOR_TRACE_H_ */

/* In case of ddk_module, kernel base has to be overridden */
#ifndef PANTHOR_TRACE_BASE
#define PANTHOR_TRACE_BASE ../../drivers/gpu/drm/panthor
#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH PANTHOR_TRACE_BASE/governor/
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE panthor_governor_trace
#include <trace/define_trace.h>
