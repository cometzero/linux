/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

/* clang-format off */

#include "panthor_fw_csffw_tl_ds.h"

int panthor_fw_trace_reg_mask(u32 mask);
void panthor_fw_trace_unreg_mask(u32 mask);

#define PANTHOR_TRACE_EVENT_REG_FN(__event_name) __event_name##_reg

#define PANTHOR_TRACE_EVENT_UNREG_FN(__event_name) __event_name##_unreg

#undef DEFINE_PANTHOR_TRACE_EVENT_FN
#ifndef TRACE_HEADER_MULTI_READ
#define DEFINE_PANTHOR_TRACE_EVENT_FN(__event_name, __event_id) \
	static inline int __event_name##_reg(void) \
	{ \
		return panthor_fw_trace_reg_mask(BIT(__event_id)); \
	} \
	static inline void __event_name##_unreg(void) \
	{ \
		panthor_fw_trace_unreg_mask(BIT(__event_id)); \
	}
#else
#define DEFINE_PANTHOR_TRACE_EVENT_FN(...)
#endif

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_iter_initial_connections,
	CSFFW_TL_EVENT_ITER_INITIAL_CONNECTIONS)
TRACE_EVENT_FN(panthor_csffw_tl_event_iter_initial_connections,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_iter_initial_connections_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, iter)
		__field(u32, iterator_type)
		__field(u32, csg)
		__field(u32, csis)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->iter = msg->iter;
		__entry->iterator_type = msg->iterator_type;
		__entry->csg = msg->csg;
		__entry->csis = msg->csis;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, iter=0x%x, iterator_type=0x%x, csg=0x%x, csis=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->iter,
			__entry->iterator_type,
			__entry->csg,
			__entry->csis),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_iter_initial_connections),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_iter_initial_connections)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_fw_state_change,
	CSFFW_TL_EVENT_FW_STATE_CHANGE)
TRACE_EVENT_FN(panthor_csffw_tl_event_fw_state_change,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_fw_state_change_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, fw_state)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->fw_state = msg->fw_state;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, fw_state=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->fw_state),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_fw_state_change),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_fw_state_change)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_cs_user_db,
	CSFFW_TL_EVENT_CS_USER_DB)
TRACE_EVENT_FN(panthor_csffw_tl_event_cs_user_db,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_cs_user_db_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, csg)
		__field(u32, cs)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->csg = msg->csg;
		__entry->cs = msg->cs;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, csg=0x%x, cs=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->csg,
			__entry->cs),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_cs_user_db),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_cs_user_db)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_cs_state_change,
	CSFFW_TL_EVENT_CS_STATE_CHANGE)
TRACE_EVENT_FN(panthor_csffw_tl_event_cs_state_change,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_cs_state_change_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, csg)
		__field(u32, cs)
		__field(u32, cs_state)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->csg = msg->csg;
		__entry->cs = msg->cs;
		__entry->cs_state = msg->cs_state;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, csg=0x%x, cs=0x%x, cs_state=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->csg,
			__entry->cs,
			__entry->cs_state),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_cs_state_change),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_cs_state_change)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_csg_state_change,
	CSFFW_TL_EVENT_CSG_STATE_CHANGE)
TRACE_EVENT_FN(panthor_csffw_tl_event_csg_state_change,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_csg_state_change_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, csg)
		__field(u32, csg_state)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->csg = msg->csg;
		__entry->csg_state = msg->csg_state;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, csg=0x%x, csg_state=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->csg,
			__entry->csg_state),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_csg_state_change),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_csg_state_change)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_cshwif_state_change,
	CSFFW_TL_EVENT_CSHWIF_STATE_CHANGE)
TRACE_EVENT_FN(panthor_csffw_tl_event_cshwif_state_change,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_cshwif_state_change_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, cshwif)
		__field(u32, tl_cshwif_state)
		__field(u32, csg)
		__field(u32, cs)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->cshwif = msg->cshwif;
		__entry->tl_cshwif_state = msg->tl_cshwif_state;
		__entry->csg = msg->csg;
		__entry->cs = msg->cs;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, cshwif=0x%x, tl_cshwif_state=0x%x, csg=0x%x, cs=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->cshwif,
			__entry->tl_cshwif_state,
			__entry->csg,
			__entry->cs),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_cshwif_state_change),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_cshwif_state_change)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_iter_state_change,
	CSFFW_TL_EVENT_ITER_STATE_CHANGE)
TRACE_EVENT_FN(panthor_csffw_tl_event_iter_state_change,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_iter_state_change_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, iter)
		__field(u32, iterator_type)
		__field(u32, iterator_state)
		__field(u32, csg)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->iter = msg->iter;
		__entry->iterator_type = msg->iterator_type;
		__entry->iterator_state = msg->iterator_state;
		__entry->csg = msg->csg;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, iter=0x%x, iterator_type=0x%x, iterator_state=0x%x, csg=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->iter,
			__entry->iterator_type,
			__entry->iterator_state,
			__entry->csg),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_iter_state_change),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_iter_state_change)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_cs_acquire_iter,
	CSFFW_TL_EVENT_CS_ACQUIRE_ITER)
TRACE_EVENT_FN(panthor_csffw_tl_event_cs_acquire_iter,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_cs_acquire_iter_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, csg)
		__field(u32, cs)
		__field(u32, iter)
		__field(u32, iterator_type)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->csg = msg->csg;
		__entry->cs = msg->cs;
		__entry->iter = msg->iter;
		__entry->iterator_type = msg->iterator_type;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, csg=0x%x, cs=0x%x, iter=0x%x, iterator_type=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->csg,
			__entry->cs,
			__entry->iter,
			__entry->iterator_type),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_cs_acquire_iter),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_cs_acquire_iter)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_cs_release_iter,
	CSFFW_TL_EVENT_CS_RELEASE_ITER)
TRACE_EVENT_FN(panthor_csffw_tl_event_cs_release_iter,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_cs_release_iter_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, csg)
		__field(u32, cs)
		__field(u32, iter)
		__field(u32, iterator_type)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->csg = msg->csg;
		__entry->cs = msg->cs;
		__entry->iter = msg->iter;
		__entry->iterator_type = msg->iterator_type;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, csg=0x%x, cs=0x%x, iter=0x%x, iterator_type=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->csg,
			__entry->cs,
			__entry->iter,
			__entry->iterator_type),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_cs_release_iter),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_cs_release_iter)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_boot_start,
	CSFFW_TL_EVENT_BOOT_START)
TRACE_EVENT_FN(panthor_csffw_tl_event_boot_start,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_boot_start_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u32, boot_mode)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->boot_mode = msg->boot_mode;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, boot_mode=0x%x",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->boot_mode),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_boot_start),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_boot_start)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_geometry_desired_ready_change,
	CSFFW_TL_EVENT_GEOMETRY_DESIRED_READY_CHANGE)
TRACE_EVENT_FN(panthor_csffw_tl_event_geometry_desired_ready_change,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_geometry_desired_ready_change_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u64, geometry_desired_ready)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->geometry_desired_ready = msg->geometry_desired_ready;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, geometry_desired_ready=0x%llx",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->geometry_desired_ready),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_geometry_desired_ready_change),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_geometry_desired_ready_change)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_shader_desired_ready_change,
	CSFFW_TL_EVENT_SHADER_DESIRED_READY_CHANGE)
TRACE_EVENT_FN(panthor_csffw_tl_event_shader_desired_ready_change,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_shader_desired_ready_change_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u64, shader_desired_ready)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->shader_desired_ready = msg->shader_desired_ready;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, shader_desired_ready=0x%llx",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->shader_desired_ready),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_shader_desired_ready_change),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_shader_desired_ready_change)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_csffw_tl_event_neural_desired_ready_change,
	CSFFW_TL_EVENT_NEURAL_DESIRED_READY_CHANGE)
TRACE_EVENT_FN(panthor_csffw_tl_event_neural_desired_ready_change,
	TP_PROTO(struct panthor_device *ptdev,
			const struct csffw_tl_event_neural_desired_ready_change_msg *msg,
			u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, timestamp)
		__field(u64, cycle_counter)
		__field(u64, neural_desired_ready)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->timestamp = timestamp;
		__entry->cycle_counter = msg->cycle_counter;
		__entry->neural_desired_ready = msg->neural_desired_ready;
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, neural_desired_ready=0x%llx",
			__get_str(dev),
			__entry->timestamp,
			__entry->cycle_counter,
			__entry->neural_desired_ready),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_csffw_tl_event_neural_desired_ready_change),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_csffw_tl_event_neural_desired_ready_change)
);

DECLARE_EVENT_CLASS(panthor_fw_generic_event_class,
	TP_PROTO(struct panthor_device *ptdev, const struct csffw_generic_tracepoint_msg *msg,
		 u64 timestamp),
	TP_ARGS(ptdev, msg, timestamp),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, ts_monotonic_raw_ns)
		__field(u64, cycle_count)
		__string(subsystem, (const char *)msg->subsystem_data)
		__string(name, (const char *)msg->name_data)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->ts_monotonic_raw_ns = timestamp;
		__entry->cycle_count = msg->cycle_counter;
		__assign_str(subsystem);
		__assign_str(name);
	),
	TP_printk("dev=%s, timestamp=%llu, cycle_counter=%llu, subsystem=%s, name=%s",
			__get_str(dev),
			__entry->ts_monotonic_raw_ns,
			__entry->cycle_count,
			__get_str(subsystem),
			__get_str(name)
	)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_fw_generic_marker, CSFFW_GENERIC_TRACEPOINT_MARKER)
DEFINE_EVENT_FN(panthor_fw_generic_event_class,
		panthor_fw_generic_marker,
		TP_PROTO(struct panthor_device *ptdev,
			 const struct csffw_generic_tracepoint_msg *msg,
			 u64 timestamp),
		TP_ARGS(ptdev, msg, timestamp),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_fw_generic_marker),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_fw_generic_marker)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_fw_generic_work_begin, CSFFW_GENERIC_TRACEPOINT_WORK_BEGIN)
DEFINE_EVENT_FN(panthor_fw_generic_event_class,
		panthor_fw_generic_work_begin,
		TP_PROTO(struct panthor_device *ptdev,
			 const struct csffw_generic_tracepoint_msg *msg,
			 u64 timestamp),
		TP_ARGS(ptdev, msg, timestamp),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_fw_generic_work_begin),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_fw_generic_work_begin)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_fw_generic_work_end, CSFFW_GENERIC_TRACEPOINT_WORK_END)
DEFINE_EVENT_FN(panthor_fw_generic_event_class,
		panthor_fw_generic_work_end,
		TP_PROTO(struct panthor_device *ptdev,
			 const struct csffw_generic_tracepoint_msg *msg,
			 u64 timestamp),
		TP_ARGS(ptdev, msg, timestamp),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_fw_generic_work_end),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_fw_generic_work_end)
);

DEFINE_PANTHOR_TRACE_EVENT_FN(panthor_fw_generic_state, CSFFW_GENERIC_TRACEPOINT_STATE)
DEFINE_EVENT_FN(panthor_fw_generic_event_class,
		panthor_fw_generic_state,
		TP_PROTO(struct panthor_device *ptdev,
			 const struct csffw_generic_tracepoint_msg *msg,
			 u64 timestamp),
		TP_ARGS(ptdev, msg, timestamp),
	PANTHOR_TRACE_EVENT_REG_FN(panthor_fw_generic_state),
	PANTHOR_TRACE_EVENT_UNREG_FN(panthor_fw_generic_state)
);

/* clang-format on */
