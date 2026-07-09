/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_FW_CSFFW_TL_EMIT_H__
#define __PANTHOR_FW_CSFFW_TL_EMIT_H__

/* clang-format off */

#include "panthor_fw_csffw_tl_ds.h"


static int deserialize_generic_tracepoint(const void *serial_msg, size_t size,
					     struct csffw_generic_tracepoint_msg *msg)
{
	size_t offset = 0;

	if (size < (sizeof(msg->msg_id) + offset))
		return -EINVAL;

	msg->msg_id = *((typeof(msg->msg_id) *) (serial_msg + offset));
	offset += sizeof(msg->msg_id);

	if (size < (sizeof(msg->timestamp) + offset))
		return -EINVAL;

	msg->timestamp = *(typeof(msg->timestamp) *) (serial_msg + offset);
	offset += sizeof(msg->timestamp);

	if (size < (sizeof(msg->cycle_counter) + offset))
		return -EINVAL;

	msg->cycle_counter = *(typeof(msg->cycle_counter) *) (serial_msg + offset);
	offset += sizeof(msg->cycle_counter);

	if (size < (sizeof(msg->subsystem_len) + offset))
		return -EINVAL;

	msg->subsystem_len = *(typeof(msg->subsystem_len) *) (serial_msg + offset);
	offset += sizeof(msg->subsystem_len);

	if (size < (msg->subsystem_len + offset))
		return -EINVAL;

	memcpy(msg->subsystem_data, serial_msg + offset, msg->subsystem_len);
	offset += msg->subsystem_len;

	if (size < (sizeof(msg->name_len) + offset))
		return -EINVAL;

	msg->name_len = *(typeof(msg->name_len) *) (serial_msg + offset);
	offset += sizeof(msg->name_len);

	if (size < (msg->name_len + offset))
		return -EINVAL;

	memcpy(msg->name_data, serial_msg + offset, msg->name_len);
	offset += msg->name_len;

	if (offset != size)
		return -EINVAL;

	return 0;
}

static int fw_parse_generic_tracepoint(struct fw_timeline_state *state, const void *buf,
				       size_t size, u64 t)
{
	struct csffw_generic_tracepoint_msg msg = { 0 };
	const struct csffw_tl_event_common_prefix *prefix = buf;
	const u32 msg_id = prefix->msg_id;
	int ret;

	/* Check if the msg is a generic tracepoint */
	if (msg_id < CSFFW_GENERIC_TRACEPOINT_MARKER || msg_id > CSFFW_GENERIC_TRACEPOINT_STATE)
		return -EINVAL;

	ret = deserialize_generic_tracepoint(buf, size, &msg);
	if (WARN_ON_ONCE(ret < 0))
		return ret;

	switch (msg_id) {
		case CSFFW_GENERIC_TRACEPOINT_MARKER: {
			trace_panthor_fw_generic_marker(state->ptdev, &msg, t);
			break;
		}
		case CSFFW_GENERIC_TRACEPOINT_WORK_BEGIN: {
			trace_panthor_fw_generic_work_begin(state->ptdev, &msg, t);
			break;
		}
		case CSFFW_GENERIC_TRACEPOINT_WORK_END: {
			trace_panthor_fw_generic_work_end(state->ptdev, &msg, t);
			break;
		}
		case CSFFW_GENERIC_TRACEPOINT_STATE: {
			trace_panthor_fw_generic_state(state->ptdev, &msg, t);
			break;
		}
		default: {
			drm_err(&state->ptdev->base, "Invalid generic tracepoint id");
			return -EINVAL;
		}
	}

	return 0;
}

static void fw_parse_event(struct fw_timeline_state *state, const void *buf, size_t size)
{
	const struct csffw_tl_event_common_prefix *prefix = buf;

	if (WARN_ON_ONCE(size < sizeof(*prefix)))
		return;

	const u64 t = panthor_gpu_to_cpu_time(state->ptdev, prefix->timestamp);
	char str[256];

	scoped_guard(rwsem_read, &state->ptdev->fw_trace.mask_lock) {
		if (!(state->ptdev->fw_trace.mask & BIT(prefix->msg_id)))
			return;
	}

	switch (prefix->msg_id) {
	case CSFFW_TL_EVENT_ITER_INITIAL_CONNECTIONS: {
		const struct csffw_tl_event_iter_initial_connections_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_iter_initial_connections(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_ITER_INITIAL_CONNECTIONS,msg_id=%u,timestamp=%llu,cycle_counter=%llu,iter=0x%x,iterator_type=0x%x,csg=0x%x,csis=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->iter,
				msg->iterator_type,
				msg->csg,
				msg->csis);
		break;
	}
	case CSFFW_TL_EVENT_FW_STATE_CHANGE: {
		const struct csffw_tl_event_fw_state_change_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_fw_state_change(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_FW_STATE_CHANGE,msg_id=%u,timestamp=%llu,cycle_counter=%llu,fw_state=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->fw_state);
		break;
	}
	case CSFFW_TL_EVENT_CS_USER_DB: {
		const struct csffw_tl_event_cs_user_db_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_cs_user_db(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_CS_USER_DB,msg_id=%u,timestamp=%llu,cycle_counter=%llu,csg=0x%x,cs=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->csg,
				msg->cs);
		break;
	}
	case CSFFW_TL_EVENT_CS_STATE_CHANGE: {
		const struct csffw_tl_event_cs_state_change_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_cs_state_change(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_CS_STATE_CHANGE,msg_id=%u,timestamp=%llu,cycle_counter=%llu,csg=0x%x,cs=0x%x,cs_state=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->csg,
				msg->cs,
				msg->cs_state);
		break;
	}
	case CSFFW_TL_EVENT_CSG_STATE_CHANGE: {
		const struct csffw_tl_event_csg_state_change_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_csg_state_change(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_CSG_STATE_CHANGE,msg_id=%u,timestamp=%llu,cycle_counter=%llu,csg=0x%x,csg_state=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->csg,
				msg->csg_state);
		break;
	}
	case CSFFW_TL_EVENT_CSHWIF_STATE_CHANGE: {
		const struct csffw_tl_event_cshwif_state_change_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_cshwif_state_change(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_CSHWIF_STATE_CHANGE,msg_id=%u,timestamp=%llu,cycle_counter=%llu,cshwif=0x%x,tl_cshwif_state=0x%x,csg=0x%x,cs=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->cshwif,
				msg->tl_cshwif_state,
				msg->csg,
				msg->cs);
		break;
	}
	case CSFFW_TL_EVENT_ITER_STATE_CHANGE: {
		const struct csffw_tl_event_iter_state_change_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_iter_state_change(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_ITER_STATE_CHANGE,msg_id=%u,timestamp=%llu,cycle_counter=%llu,iter=0x%x,iterator_type=0x%x,iterator_state=0x%x,csg=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->iter,
				msg->iterator_type,
				msg->iterator_state,
				msg->csg);
		break;
	}
	case CSFFW_TL_EVENT_CS_ACQUIRE_ITER: {
		const struct csffw_tl_event_cs_acquire_iter_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_cs_acquire_iter(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_CS_ACQUIRE_ITER,msg_id=%u,timestamp=%llu,cycle_counter=%llu,csg=0x%x,cs=0x%x,iter=0x%x,iterator_type=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->csg,
				msg->cs,
				msg->iter,
				msg->iterator_type);
		break;
	}
	case CSFFW_TL_EVENT_CS_RELEASE_ITER: {
		const struct csffw_tl_event_cs_release_iter_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_cs_release_iter(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_CS_RELEASE_ITER,msg_id=%u,timestamp=%llu,cycle_counter=%llu,csg=0x%x,cs=0x%x,iter=0x%x,iterator_type=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->csg,
				msg->cs,
				msg->iter,
				msg->iterator_type);
		break;
	}
	case CSFFW_TL_EVENT_BOOT_START: {
		const struct csffw_tl_event_boot_start_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_boot_start(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_BOOT_START,msg_id=%u,timestamp=%llu,cycle_counter=%llu,boot_mode=0x%x",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->boot_mode);
		break;
	}
	case CSFFW_TL_EVENT_GEOMETRY_DESIRED_READY_CHANGE: {
		const struct csffw_tl_event_geometry_desired_ready_change_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_geometry_desired_ready_change(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_GEOMETRY_DESIRED_READY_CHANGE,msg_id=%u,timestamp=%llu,cycle_counter=%llu,geometry_desired_ready=0x%llx",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->geometry_desired_ready);
		break;
	}
	case CSFFW_TL_EVENT_SHADER_DESIRED_READY_CHANGE: {
		const struct csffw_tl_event_shader_desired_ready_change_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_shader_desired_ready_change(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_SHADER_DESIRED_READY_CHANGE,msg_id=%u,timestamp=%llu,cycle_counter=%llu,shader_desired_ready=0x%llx",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->shader_desired_ready);
		break;
	}
	case CSFFW_TL_EVENT_NEURAL_DESIRED_READY_CHANGE: {
		const struct csffw_tl_event_neural_desired_ready_change_msg *msg = buf;

		if (WARN_ON_ONCE(sizeof(*msg) != size))
			return;
		trace_panthor_csffw_tl_event_neural_desired_ready_change(state->ptdev, msg, t);
		csffw_emit_generic_marker(state, str, sizeof(str), prefix->msg_id,
				"msg_name=TL_EVENT_NEURAL_DESIRED_READY_CHANGE,msg_id=%u,timestamp=%llu,cycle_counter=%llu,neural_desired_ready=0x%llx",
				msg->msg_id,
				t,
				msg->cycle_counter,
				msg->neural_desired_ready);
		break;
	}
	default:
		if (!fw_parse_generic_tracepoint(state, buf, size, t))
			break;

		dev_dbg(state->ptdev->base.dev, "unknown message id: %d\n", prefix->msg_id);
		print_hex_dump(KERN_DEBUG, " ", DUMP_PREFIX_NONE, 32, 4, buf, size, false);
		break;
	}
}

/* clang-format on */

#endif
