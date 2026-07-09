/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_FW_CSFFW_TL_DS_H__
#define __PANTHOR_FW_CSFFW_TL_DS_H__

#include <linux/types.h>

/* clang-format off */

enum csffw_tl_msg_id {
	CSFFW_TL_ENUM,
	CSFFW_TL_EVENT_ITER_INITIAL_CONNECTIONS,
	CSFFW_TL_EVENT_FW_STATE_CHANGE,
	CSFFW_TL_EVENT_CS_USER_DB,
	CSFFW_TL_EVENT_CS_STATE_CHANGE,
	CSFFW_TL_EVENT_CSG_STATE_CHANGE,
	CSFFW_TL_EVENT_CSHWIF_STATE_CHANGE,
	CSFFW_TL_EVENT_ITER_STATE_CHANGE,
	CSFFW_TL_EVENT_CS_ACQUIRE_ITER,
	CSFFW_TL_EVENT_CS_RELEASE_ITER,
	CSFFW_TL_EVENT_BOOT_START,
	CSFFW_TL_EVENT_GEOMETRY_DESIRED_READY_CHANGE,
	CSFFW_TL_EVENT_SHADER_DESIRED_READY_CHANGE,
	CSFFW_TL_EVENT_NEURAL_DESIRED_READY_CHANGE,
	CSFFW_TRACEPOINT_COUNT,
};

#define CSFFW_GENERIC_TRACEPOINT_MSG_ID_BASE CSFFW_TRACEPOINT_COUNT


/*
 * Generic tracepoint string storage size.
 *
 * The trace format uses uint8_t length fields, so the largest representable
 * string payload is 255 bytes even though the storage is 256 bytes.
 */
#define CSFFW_GENERIC_TRACEPOINT_STRING_STORAGE_LEN 256U

/* Message ids of generic trace events. */
enum csffw_generic_tracepoint_msg_id {
	CSFFW_GENERIC_TRACEPOINT_MARKER = CSFFW_GENERIC_TRACEPOINT_MSG_ID_BASE,
	CSFFW_GENERIC_TRACEPOINT_WORK_BEGIN,
	CSFFW_GENERIC_TRACEPOINT_WORK_END,
	CSFFW_GENERIC_TRACEPOINT_STATE,
	CSFFW_GENERIC_TRACEPOINT_COUNT,
};

/* Generic tracepoint message payload shared by marker/work/state events. */
struct csffw_generic_tracepoint_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u8 subsystem_len;
	u8 subsystem_data[CSFFW_GENERIC_TRACEPOINT_STRING_STORAGE_LEN];
	u8 name_len;
	u8 name_data[CSFFW_GENERIC_TRACEPOINT_STRING_STORAGE_LEN];
} __packed;

_Static_assert(
	sizeof(struct csffw_generic_tracepoint_msg) == 0
		+ sizeof(u32)						   /* msg_id */
		+ sizeof(u64)						   /* timestamp */
		+ sizeof(u64)						   /* cycle_counter */
		+ sizeof(u8)						   /* subsystem_len */
		+ sizeof(u8) * CSFFW_GENERIC_TRACEPOINT_STRING_STORAGE_LEN /* subsystem_data */
		+ sizeof(u8)						   /* name_len */
		+ sizeof(u8) * CSFFW_GENERIC_TRACEPOINT_STRING_STORAGE_LEN /* name_data */
	, "Unexpected size of csffw_generic_tracepoint_msg!");

struct csffw_tl_event_common_prefix {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
} __packed __aligned(4);

struct csffw_tl_event_iter_initial_connections_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 iter;
	u32 iterator_type;
	u32 csg;
	u32 csis;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_iter_initial_connections_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* iter */
		+ sizeof(u32) /* iterator_type */
		+ sizeof(u32) /* csg */
		+ sizeof(u32) /* csis */
	, "Unexpected size of csffw_tl_event_iter_initial_connections_msg!");

struct csffw_tl_event_fw_state_change_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 fw_state;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_fw_state_change_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* fw_state */
	, "Unexpected size of csffw_tl_event_fw_state_change_msg!");

struct csffw_tl_event_cs_user_db_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 csg;
	u32 cs;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_cs_user_db_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* csg */
		+ sizeof(u32) /* cs */
	, "Unexpected size of csffw_tl_event_cs_user_db_msg!");

struct csffw_tl_event_cs_state_change_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 csg;
	u32 cs;
	u32 cs_state;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_cs_state_change_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* csg */
		+ sizeof(u32) /* cs */
		+ sizeof(u32) /* cs_state */
	, "Unexpected size of csffw_tl_event_cs_state_change_msg!");

struct csffw_tl_event_csg_state_change_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 csg;
	u32 csg_state;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_csg_state_change_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* csg */
		+ sizeof(u32) /* csg_state */
	, "Unexpected size of csffw_tl_event_csg_state_change_msg!");

struct csffw_tl_event_cshwif_state_change_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 cshwif;
	u32 tl_cshwif_state;
	u32 csg;
	u32 cs;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_cshwif_state_change_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* cshwif */
		+ sizeof(u32) /* tl_cshwif_state */
		+ sizeof(u32) /* csg */
		+ sizeof(u32) /* cs */
	, "Unexpected size of csffw_tl_event_cshwif_state_change_msg!");

struct csffw_tl_event_iter_state_change_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 iter;
	u32 iterator_type;
	u32 iterator_state;
	u32 csg;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_iter_state_change_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* iter */
		+ sizeof(u32) /* iterator_type */
		+ sizeof(u32) /* iterator_state */
		+ sizeof(u32) /* csg */
	, "Unexpected size of csffw_tl_event_iter_state_change_msg!");

struct csffw_tl_event_cs_acquire_iter_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 csg;
	u32 cs;
	u32 iter;
	u32 iterator_type;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_cs_acquire_iter_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* csg */
		+ sizeof(u32) /* cs */
		+ sizeof(u32) /* iter */
		+ sizeof(u32) /* iterator_type */
	, "Unexpected size of csffw_tl_event_cs_acquire_iter_msg!");

struct csffw_tl_event_cs_release_iter_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 csg;
	u32 cs;
	u32 iter;
	u32 iterator_type;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_cs_release_iter_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* csg */
		+ sizeof(u32) /* cs */
		+ sizeof(u32) /* iter */
		+ sizeof(u32) /* iterator_type */
	, "Unexpected size of csffw_tl_event_cs_release_iter_msg!");

struct csffw_tl_event_boot_start_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u32 boot_mode;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_boot_start_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u32) /* boot_mode */
	, "Unexpected size of csffw_tl_event_boot_start_msg!");

struct csffw_tl_event_geometry_desired_ready_change_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u64 geometry_desired_ready;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_geometry_desired_ready_change_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u64) /* geometry_desired_ready */
	, "Unexpected size of csffw_tl_event_geometry_desired_ready_change_msg!");

struct csffw_tl_event_shader_desired_ready_change_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u64 shader_desired_ready;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_shader_desired_ready_change_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u64) /* shader_desired_ready */
	, "Unexpected size of csffw_tl_event_shader_desired_ready_change_msg!");

struct csffw_tl_event_neural_desired_ready_change_msg {
	u32 msg_id;
	u64 timestamp;
	u64 cycle_counter;
	u64 neural_desired_ready;
} __packed __aligned(4);

_Static_assert(
	sizeof(struct csffw_tl_event_neural_desired_ready_change_msg) == 0
		+ sizeof(u32) /* msg_id */
		+ sizeof(u64) /* timestamp */
		+ sizeof(u64) /* cycle_count */
		+ sizeof(u64) /* neural_desired_ready */
	, "Unexpected size of csffw_tl_event_neural_desired_ready_change_msg!");

/* clang-format on */

#endif
