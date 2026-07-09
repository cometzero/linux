/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#if !defined(_PANTHOR_SYSTEM_TRACE_H_) || defined(TRACE_HEADER_MULTI_READ)
#define _PANTHOR_SYSTEM_TRACE_H_

#undef TRACE_SYSTEM
#define TRACE_SYSTEM panthor_unstable_system

#include <linux/tracepoint.h>
#include <linux/cleanup.h>
#include <linux/device.h>

#define get_reset_cmd(cmd) \
	__print_symbolic(cmd, \
			 {CMD_SOFT_RESET, "SOFT_RESET"}, \
			 {CMD_HARD_RESET, "HARD_RESET"})


/**
 * DOC: Panthor AM System tracepoints
 * ==================================
 *
 * NOTE: Traces are unstable currently.
 *
 * These tracepoints are used to identify key events in the Access Manager (AM)
 * part of the Panthor System driver.
 */

/**
 * DOC: panthor_system_am_system_reset - The system is attempting a reset.
 * - ``dev``: Unique device identifier.
 * - ``cmd``: The type of reset issued can by of value ``SOFT_RESET``
 *   or ``HARD_RESET``.
 */
TRACE_EVENT(panthor_system_am_system_reset,
	TP_PROTO(struct device *dev, u32 cmd),
	TP_ARGS(dev, cmd),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(u32, cmd)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->cmd = cmd;
	),
	TP_printk("dev=%s, cmd=%s",
		__get_str(dev_name),
		get_reset_cmd(__entry->cmd)
	)
);

TRACE_EVENT(panthor_system_pm_state,
	TP_PROTO(
		struct device *dev,
		const char *state
	),
	TP_ARGS(dev, state),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__string(state, state)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__assign_str(state);
	),
	TP_printk(
		"dev=%s, state=%s",
		__get_str(dev_name),
		__get_str(state)
	)
);

#define trace_panthor_system_pm_resume_start(__dev) \
	trace_panthor_system_pm_state(__dev, "RESUME_START")
#define trace_panthor_system_pm_resume_end(__dev) \
	trace_panthor_system_pm_state(__dev, "RESUME_END")
#define trace_panthor_system_pm_suspend_start(__dev) \
	trace_panthor_system_pm_state(__dev, "SUSPEND_START")
#define trace_panthor_system_pm_suspend_end(__dev) \
	trace_panthor_system_pm_state(__dev, "SUSPEND_END")



#endif /* _PANTHOR_SYSTEM_TRACE_H_ */

#ifndef __PANTHOR_ARB_TRACE_H__
#define __PANTHOR_ARB_TRACE_H__

DEFINE_GUARD(trace_panthor_system_pm_resume, struct device *,
	     trace_panthor_system_pm_resume_start(_T),
	     trace_panthor_system_pm_resume_end(_T))
DEFINE_GUARD(trace_panthor_system_pm_suspend, struct device *,
	     trace_panthor_system_pm_suspend_start(_T),
	     trace_panthor_system_pm_suspend_end(_T))


#endif /* __PANTHOR_ARB_TRACE_H__ */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH ../../drivers/gpu/drm/panthor/system/
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE panthor_system_trace
#include <trace/define_trace.h>
