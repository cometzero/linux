/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#if !defined(_PANTHOR_ARBITRATION_TRACE_H_) || defined(TRACE_HEADER_MULTI_READ)
#define _PANTHOR_ARBITRATION_TRACE_H_

#undef TRACE_SYSTEM
#define TRACE_SYSTEM panthor_unstable_arbitration

#include <linux/tracepoint.h>
#include <linux/cleanup.h>
#include <linux/device.h>

#include "panthor_arbitration.h"
#include "panthor_partition_control.h"
#include "am/panthor_arb_vm_protocol.h"

/**
 * DOC: Virtualization tracepoints (panthor_arbitration)
 * =====================================================
 *
 * NOTE: Traces are unstable currently.
 *
 * These tracepoints cover Panthor's virtualization stack.
 * They can be used to gather timing metrics for profiling
 * purposes.
 */

/**
 * DOC: panthor_arbitration_rg_process_msg - The resource group has received and
 *                                           is processing a message.
 *
 * It can be of value:
 * - ``VM_ARB_INIT``: Initiate or complete handshake.
 * - ``VM_ARB_GPU_REQUEST``: VM has yielded the GPU.
 * - ``VM_ARB_GPU_STOPPED``: GPU access requested.
 */
TRACE_EVENT(panthor_arbitration_rg_process_msg,
	TP_PROTO(struct device *dev, u8 message_id),
	TP_ARGS(dev, message_id),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(u8, message_id)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->message_id = message_id;
	),
	TP_printk("dev=%s, message_id=%s",
		  __get_str(dev_name),
		  __print_symbolic(__entry->message_id,
				   {VM_ARB_INIT, "VM_ARB_INIT"},
				   {VM_ARB_GPU_REQUEST, "VM_ARB_GPU_REQUEST"},
				   {VM_ARB_GPU_STOPPED, "VM_ARB_GPU_STOPPED"}
		  )
	)
);


/**
 * DOC: panthor_arbitration_pm_idle - A runtime idle has begun in the
 *                                    arbitration system.
 *
 * - ``dev``: Unique device identifier.
 * - ``ret``: The error status of the idle call.
 */
TRACE_EVENT(panthor_arbitration_pm_idle,
	TP_PROTO(
		struct device *dev,
		int ret
	),
	TP_ARGS(dev, ret),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(int, ret)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->ret = ret;
	),
	TP_printk(
		"dev=%s, ret=%pe",
		__get_str(dev_name),
		ERR_PTR(__entry->ret)
	)
);

DECLARE_EVENT_CLASS(panthor_arbitration_msg_event_class,
	TP_PROTO(struct device *dev, u32 aw_id, u64 msg),
	TP_ARGS(dev, aw_id, msg),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(u32, aw_id)
		__field(u64, msg)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->aw_id = aw_id;
		__entry->msg = msg;
	),
	TP_printk("dev=%s, aw_id=%u, msg_id=%s, raw_msg=0x%llx",
		  __get_str(dev_name), __entry->aw_id,
		  __print_symbolic(__entry->msg & MESSAGE_ID_MASK,
				   {VM_ARB_INIT, "VM_ARB_INIT"},
				   {VM_ARB_GPU_REQUEST, "VM_ARB_GPU_REQUEST"},
				   {VM_ARB_GPU_STOPPED, "VM_ARB_GPU_STOPPED"},
				   {ARB_VM_GPU_STOP, "ARB_VM_GPU_STOP"},
				   {ARB_VM_INIT, "ARB_VM_INIT"}
		  ),
		  __entry->msg
	)
);

/**
 * DOC: panthor_arbitration_msg_send - The arbitration driver sent a message to
 *                                     an Access Window.
 *
 * - ``dev``: Unique device identifier.
 * - ``aw_id``: The affecting access window id.
 * - ``msg_id``: String identifier for the message id.
 * - ``raw_msg``: The raw message in hex.
 */
DEFINE_EVENT(panthor_arbitration_msg_event_class,
	     panthor_arbitration_msg_send,
	     TP_PROTO(struct device *dev, u32 aw_id, u64 msg),
	     TP_ARGS(dev, aw_id, msg));

/**
 * DOC: panthor_arbitration_msg_recv - The arbitration subsystem has received
 *                                     a message.
 *
 * - ``dev``: Unique device identifier.
 * - ``aw_id``: The affecting access window id.
 * - ``msg_id``: String identifier for the message id.
 * - ``raw_msg``: The raw message in hex.
 */
DEFINE_EVENT(panthor_arbitration_msg_event_class,
	     panthor_arbitration_msg_recv,
	     TP_PROTO(struct device *dev, u32 aw_id, u64 msg),
	     TP_ARGS(dev, aw_id, msg));

/**
 * DOC: panthor_arbitration_assign_slices - Slices assigned to partition.
 * - ``dev``: Unique device identifier.
 * - ``slice_mask``: Hex value of the slice mask.
 */
TRACE_EVENT(panthor_arbitration_assign_slices,
	TP_PROTO(
		struct device *dev,
		u32 slice_mask
	),
	TP_ARGS(dev, slice_mask),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(u32, slice_mask)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->slice_mask = slice_mask;
	),
	TP_printk(
		"dev=%s, slice_mask=0x%x",
		__get_str(dev_name),
		__entry->slice_mask
	)
);

/**
 * DOC: panthor_arbitration_assign_aw - GPU or partition has been
 *                                      assigned to a given AW.
 *
 * - ``dev``: Unique device identifier.
 * - ``aw_id``: The affecting access window id.
 */
TRACE_EVENT(panthor_arbitration_assign_aw,
	TP_PROTO(
		struct device *dev,
		u32 aw_id
	),
	TP_ARGS(dev, aw_id),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(u32, aw_id)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->aw_id = aw_id;
	),
	TP_printk(
		"dev=%s, aw_id=%u",
		__get_str(dev_name),
		__entry->aw_id
	)
);

#define __print_partition_command(cmd) \
	__print_symbolic(cmd, \
			{CMD_YIELD_IDLE, "YIELD_IDLE"}, \
			{CMD_YIELD_NOW,  "YIELD_NOW"}, \
			{CMD_CLOSE_WINDOW, "CLOSE_WINDOW"}, \
			{CMD_OPEN_WINDOW, "OPEN_WINDOW"}, \
			{CREATE_PARTITION, "CREATE_PARTITION"}, \
			{DEALLOCATE_PARTITION, "DEALLOCATE_PARTITION"}, \
			{RECOVER_PARTITION, "RECOVER_PARTITION"} \
		)

/**
 * DOC: panthor_arbitration_partition_command - The arbitration driver has sent
 *                                              a command to the GPU.
 *
 * - ``dev``: Unique device identifier.
 * - ``cmd``: The command sent to the GPU can be one of:
 *     - ``YIELD_IDLE``: The VM should yield as soon as it is idle.
 *     - ``YIELD_NOW``: The VM should yield immediately.
 *     - ``CLOSE_WINDOW``: Close Access Window.
 *     - ``OPEN_WINDOW``: Open Access Window.
 */
TRACE_EVENT(panthor_arbitration_partition_command,
	TP_PROTO(
		struct device *dev,
		u32 cmd
	),
	TP_ARGS(dev, cmd),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(u32, cmd)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->cmd = FIELD_GET(GENMASK(7, 0), cmd);
	),
	TP_printk(
		"dev=%s, cmd=%s",
		__get_str(dev_name),
		__print_partition_command(__entry->cmd)
	)
);

DECLARE_EVENT_CLASS(panthor_arbitration_generic_event_class,
		    TP_PROTO(struct device *dev),
		    TP_ARGS(dev),
		    TP_STRUCT__entry(
			__string(dev_name, dev_name(dev))
		    ),
		    TP_fast_assign(
			__assign_str(dev_name);
		    ),
		    TP_printk("dev=%s", __get_str(dev_name))
);

/**
 * DOC: panthor_arbitration_partition_reset_done - The partition reset has completed.
 * - ``dev``: Unique device identifier.
 *
 * This can be used alongside tracepoint ``panthor_arbitration_partition_command``:
 * - ``YIELD_IDLE`` to profile the time taken to yield the GPU.
 * - ``OPEN_WINDOW`` to profile the time taken to grant the next GPU request.
 */
DEFINE_EVENT(panthor_arbitration_generic_event_class,
	     panthor_arbitration_partition_reset_done,
	     TP_PROTO(struct device *dev),
	     TP_ARGS(dev));

/**
 * DOC: panthor_arbitration_partition_reset - The arbitration driver has issued
 *                                            a partition reset  to the GPU.
 *
 * - ``dev``: Unique device identifier.
 * - ``cmd``: The command sent to the GPU can be one of:
 *     - ``YIELD_IDLE``: The VM should yield as soon as it is idle.
 *     - ``YIELD_NOW``: The VM should yield immediately.
 *     - ``CLOSE_WINDOW``: Close Access Window.
 *     - ``OPEN_WINDOW``: Open Access Window.
 */
DEFINE_EVENT(panthor_arbitration_generic_event_class,
	     panthor_arbitration_partition_reset,
	     TP_PROTO(struct device *dev),
	     TP_ARGS(dev));

/**
 * DOC: panthor_arbitration_rg_irq - The resource group has received an irq.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_arbitration_generic_event_class,
	     panthor_arbitration_rg_irq,
	     TP_PROTO(struct device *dev),
	     TP_ARGS(dev));

/**
 * DOC: panthor_arbitration_pm_resume_start - Resume has begun.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_arbitration_generic_event_class,
	     panthor_arbitration_pm_resume_start,
	     TP_PROTO(struct device *dev),
	     TP_ARGS(dev));

/**
 * DOC: panthor_arbitration_pm_resume_end - Resume has completed.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_arbitration_generic_event_class,
	     panthor_arbitration_pm_resume_end,
	     TP_PROTO(struct device *dev),
	     TP_ARGS(dev));

/**
 * DOC: panthor_arbitration_pm_suspend_start - Suspend has begun.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_arbitration_generic_event_class,
	     panthor_arbitration_pm_suspend_start,
	     TP_PROTO(struct device *dev),
	     TP_ARGS(dev));

/**
 * DOC: panthor_arbitration_pm_suspend_end - Suspend has completed.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_arbitration_generic_event_class,
	     panthor_arbitration_pm_suspend_end,
	     TP_PROTO(struct device *dev),
	     TP_ARGS(dev));

TRACE_DEFINE_ENUM(HANDSHAKE_INIT);
TRACE_DEFINE_ENUM(HANDSHAKE_IN_PROGRESS);
TRACE_DEFINE_ENUM(HANDSHAKE_DONE);
TRACE_DEFINE_ENUM(HANDSHAKE_FAILED);

#define show_aw_state(state)					    \
	__print_symbolic(state,					    \
		{ HANDSHAKE_INIT,	 "HANDSHAKE_INIT" },	    \
		{ HANDSHAKE_IN_PROGRESS, "HANDSHAKE_IN_PROGRESS" }, \
		{ HANDSHAKE_DONE,	 "HANDSHAKE_DONE" },	    \
		{ HANDSHAKE_FAILED,	 "HANDSHAKE_FAILED" })

/**
 * DOC: panthor_arbitration_aw_state - Arbitration access window state
 *                                     transition.
 *
 * - ``dev``: Unique device identifier.
 * - ``aw_id``: The affecting access window id.
 * - ``from``: Original state.
 * - ``to``: New state.
 *
 * States can be of value:
 * - ``HANDSHAKE_INIT``
 * - ``HANDSHAKE_IN_PROGRESS``
 * - ``HANDSHAKE_DONE``
 * - ``HANDSHAKE_FAILED``
 */
TRACE_EVENT(panthor_arbitration_aw_state,
	TP_PROTO(
		struct device *dev,
		u32 aw_id,
		u32 from_state,
		u32 to_state
	),
	TP_ARGS(dev, aw_id, from_state, to_state),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(u32, aw_id)
		__field(u32, from_state)
		__field(u32, to_state)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->aw_id = aw_id;
		__entry->from_state = from_state;
		__entry->to_state = to_state;
	),
	TP_printk(
		"dev=%s, aw_id=%d, from=%s, to=%s",
		__get_str(dev_name),
		__entry->aw_id,
		show_aw_state(__entry->from_state),
		show_aw_state(__entry->to_state)
	)
);

TRACE_DEFINE_ENUM(PANTHOR_VM_STATE_STOPPED);
TRACE_DEFINE_ENUM(PANTHOR_VM_STATE_REQUEST);
TRACE_DEFINE_ENUM(PANTHOR_VM_STATE_ACTIVE);
TRACE_DEFINE_ENUM(PANTHOR_VM_STATE_STOPPING);
TRACE_DEFINE_ENUM(PANTHOR_VM_STATE_STOPPED_PENDING);

#define show_vm_state(state)							\
	__print_symbolic(state,							\
		{ PANTHOR_VM_STATE_STOPPED,		"STOPPED" },		\
		{ PANTHOR_VM_STATE_REQUEST,		"REQUEST" },		\
		{ PANTHOR_VM_STATE_ACTIVE,		"ACTIVE" },		\
		{ PANTHOR_VM_STATE_STOPPING,		"STOPPING" },		\
		{ PANTHOR_VM_STATE_STOPPED_PENDING,	"STOPPED_PENDING" })

/**
 * DOC: panthor_arbitration_vm_state - Arbitration vm state transition
 *
 * - ``dev``: Unique device identifier.
 * - ``aw_id``: The affecting access window id.
 * - ``from``: Original state.
 * - ``to``: New state.
 *
 * States can be of value:
 * - ``STOPPED``
 * - ``REQUEST``
 * - ``ACTIVE``
 * - ``STOPPING``
 */
TRACE_EVENT(panthor_arbitration_vm_state,
	TP_PROTO(
		struct device *dev,
		u32 aw_id,
		u32 from_state,
		u32 to_state
	),
	TP_ARGS(dev, aw_id, from_state, to_state),
	TP_STRUCT__entry(
		__string(dev_name, dev_name(dev))
		__field(u32, aw_id)
		__field(u32, from_state)
		__field(u32, to_state)
	),
	TP_fast_assign(
		__assign_str(dev_name);
		__entry->aw_id = aw_id;
		__entry->from_state = from_state;
		__entry->to_state = to_state;
	),
	TP_printk(
		"dev=%s, aw_id=%d, from=%s, to=%s",
		__get_str(dev_name),
		__entry->aw_id,
		show_vm_state(__entry->from_state),
		show_vm_state(__entry->to_state)
	)
);

#endif /* _PANTHOR_ARBITRATION_TRACE_H_ */

#ifndef __PANTHOR_ARB_TRACE_H__
#define __PANTHOR_ARB_TRACE_H__

DEFINE_GUARD(trace_panthor_arbitration_pm_resume, struct device *,
	     trace_panthor_arbitration_pm_resume_start(_T),
	     trace_panthor_arbitration_pm_resume_end(_T))
#define trace_panthor_arbitration_pm_resume_guard(__dev) \
	guard(trace_panthor_arbitration_pm_resume)(__dev)
DEFINE_GUARD(trace_panthor_arbitration_pm_suspend, struct device *,
	     trace_panthor_arbitration_pm_suspend_start(_T),
	     trace_panthor_arbitration_pm_suspend_end(_T))
#define trace_panthor_arbitration_pm_suspend_guard(__dev) \
	guard(trace_panthor_arbitration_pm_suspend)(__dev)

#endif /* __PANTHOR_ARB_TRACE_H__ */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH ../../drivers/gpu/drm/panthor/arbitration/
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE panthor_arbitration_trace
#include <trace/define_trace.h>
