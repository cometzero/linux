/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */

#ifndef __PANTHOR_CSF_FW_IFACE_H__
#define __PANTHOR_CSF_FW_IFACE_H__

#include <linux/types.h>
#include <linux/spinlock.h>

#define MAX_CSGS				31
#define MAX_CS_PER_CSG			32

#define MAX_DOORBELLS			64

#define CS_USER_INPUT_BLOCK_SIZE 0x40
#define CS_USER_OUTPUT_BLOCK_SIZE 0x40

/**
 * struct panthor_csf_fw_binary_hdr - Firmware binary header.
 */
struct panthor_csf_fw_binary_hdr {
	/** @magic: Magic value to check binary validity. */
	u32 magic;
#define CSF_FW_BINARY_HEADER_MAGIC		0xc3f13a6e

	/** @minor: Minor FW version. */
	u8 minor;

	/** @major: Major FW version. */
	u8 major;
#define CSF_FW_BINARY_HEADER_MAJOR_MAX		0

	/** @padding1: MBZ. */
	u16 padding1;

	/** @version_hash: FW version hash. */
	u32 version_hash;

	/** @padding2: MBZ. */
	u32 padding2;

	/** @size: FW binary size. */
	u32 size;
};

struct panthor_csf_fw_ringbuf_input_iface {
	u64 insert;
	u64 extract;
};

struct panthor_csf_fw_ringbuf_output_iface {
	u64 extract;
	u32 active;
};

struct panthor_csf_fw_cs_control_iface {
#define CS_FEATURES_WORK_REGS(x)		(((x) & GENMASK(7, 0)) + 1)
#define CS_FEATURES_SCOREBOARDS(x)		(((x) & GENMASK(15, 8)) >> 8)
#define CS_FEATURES_COMPUTE			BIT(16)
#define CS_FEATURES_FRAGMENT			BIT(17)
#define CS_FEATURES_TILER			BIT(18)
	/* CSF v4.6 */
#define CS_FEATURES_NEURAL			BIT(19)
	u32 features;
	u32 input_va;
	u32 output_va;
};

struct panthor_csf_fw_cs_input_iface {
#define CS_STATE_MASK				GENMASK(2, 0)
#define CS_STATE_STOP				0
#define CS_STATE_START				1
#define CS_EXTRACT_EVENT			BIT(4)
#define CS_IDLE_SYNC_WAIT			BIT(8)
#define CS_IDLE_PROTM_PENDING			BIT(9)
#define CS_IDLE_EMPTY				BIT(10)
#define CS_IDLE_RESOURCE_REQ			BIT(11)
	/* CSF v2.8 */
#define CS_IDLE_SHARED_SB_DEC			BIT(12)

#define CS_TILER_OOM				BIT(26)
#define CS_PROTM_PENDING			BIT(27)
#define CS_FATAL				BIT(30)
#define CS_FAULT				BIT(31)
#define CS_REQ_MASK				(CS_STATE_MASK | \
						 CS_EXTRACT_EVENT | \
						 CS_IDLE_SYNC_WAIT | \
						 CS_IDLE_PROTM_PENDING | \
						 CS_IDLE_EMPTY | \
						 CS_IDLE_RESOURCE_REQ)
#define CS_EVT_MASK				(CS_TILER_OOM | \
						 CS_PROTM_PENDING | \
						 CS_FATAL | \
						 CS_FAULT)
	u32 req;

#define CS_CONFIG_PRIORITY(x)			((x) & GENMASK(3, 0))
#define CS_CONFIG_DOORBELL(x)			(((x) << 8) & GENMASK(15, 8))
	u32 config;
	u32 reserved1;
	u32 ack_irq_mask;
	u64 ringbuf_base;
	u32 ringbuf_size;
	u32 reserved2;
	u64 heap_start;
	u64 heap_end;
	u64 ringbuf_input;
	u64 ringbuf_output;
#define CS_INSTR_CONFIG_JASID(x)		((x) & GENMASK(3, 0))
#define CS_INSTR_CONFIG_EVENT_SIZE(x)		((x << 4) & GENMASK(7, 4))
#define CS_INSTR_CONFIG_EVENT_STATE(x)		((x << 16) & GENMASK(23, 16))
	u32 instr_config;
	u32 instrbuf_size;
	u64 instrbuf_base;
	u64 instrbuf_offset_ptr;
};

struct panthor_csf_fw_cs_output_iface {
	u32 ack;
	u32 reserved1[15];
	u64 status_cmd_ptr;

#define CS_STATUS_WAIT_SB_MASK			GENMASK(15, 0)
#define CS_STATUS_WAIT_SB_SRC_MASK		GENMASK(19, 16)
#define CS_STATUS_WAIT_SB_SRC_NONE		(0 << 16)
#define CS_STATUS_WAIT_SB_SRC_WAIT		(8 << 16)
	/* CSF v2.8 */
#define CS_STATUS_WAIT_SB_SRC_NEXT_SB_ENTRY	(9 << 16)
#define CS_STATUS_WAIT_SB_SRC_SHARED_SB_DEC	(10 << 16)

#define CS_STATUS_WAIT_SYNC_COND_LE		(0 << 24)
#define CS_STATUS_WAIT_SYNC_COND_GT		(1 << 24)
	/* CSF v1.4 */
#define CS_STATUS_WAIT_SYNC_COND_GE		(5 << 24)

#define CS_STATUS_WAIT_SYNC_COND_MASK		GENMASK(27, 24)
#define CS_STATUS_WAIT_PROTM			BIT(29)
#define CS_STATUS_WAIT_SYNC_64B			BIT(30)
#define CS_STATUS_WAIT_SYNC			BIT(31)
	u32 status_wait;
	/* CSF v4.6 */
#define CS_STATUS_REQ_RES_NEURAL_REQUESTED	BIT(4)
#define CS_STATUS_REQ_RES_RESTRICTED_REQUESTED	BIT(5)
#define CS_STATUS_REQ_RES_NEURAL_GRANTED	BIT(20)
#define CS_STATUS_REQ_RES_RESTRICTED_GRANTED	BIT(21)
	u32 status_req_resource;
	u64 status_wait_sync_ptr;
	u32 status_wait_sync_value;
	u32 status_scoreboards;

#define CS_STATUS_BLOCKED_REASON_UNBLOCKED	0
#define CS_STATUS_BLOCKED_REASON_SB_WAIT	1
#define CS_STATUS_BLOCKED_REASON_SYNC_WAIT	3
#define CS_STATUS_BLOCKED_REASON_DEFERRED	4
#define CS_STATUS_BLOCKED_REASON_RESOURCE	5
#define CS_STATUS_BLOCKED_REASON_FLUSH		6
#define CS_STATUS_BLOCKED_REASON_MASK		GENMASK(3, 0)
	u32 status_blocked_reason;
	u32 status_wait_sync_value_hi;
	u32 reserved2[6];
	u32 fault;
	u32 fatal;
	u64 fault_info;
	u64 fatal_info;
	u32 reserved3[2];
	u32 fault_trace_id0;
	u32 fault_trace_id1;
	u32 fault_trace_task;
	u32 reserved5;
	u32 fatal_trace_id0;
	u32 fatal_trace_id1;
	u32 fatal_trace_task;
	u32 reserved6;
	u32 heap_vt_start;
	u32 heap_vt_end;
	u32 reserved4;
	u32 heap_frag_end;
	u64 heap_address;
};

struct panthor_csf_fw_csg_control_iface {
	u32 features;
	u32 input_va;
	u32 output_va;
	u32 suspend_size;
	u32 protm_suspend_size;
	u32 stream_num;
	u32 stream_stride;
};

struct panthor_csf_fw_csg_input_iface {
#define CSG_STATE_MASK				GENMASK(2, 0)
#define CSG_STATE_TERMINATE			0
#define CSG_STATE_START				1
#define CSG_STATE_SUSPEND			2
#define CSG_STATE_RESUME			3
#define CSG_ENDPOINT_CONFIG			BIT(4)
#define CSG_STATUS_UPDATE			BIT(5)
#define CSG_SYNC_UPDATE				BIT(28)
#define CSG_IDLE				BIT(29)
#define CSG_DOORBELL				BIT(30)
#define CSG_PROGRESS_TIMER_EVENT		BIT(31)
#define CSG_REQ_MASK				(CSG_STATE_MASK | \
						 CSG_ENDPOINT_CONFIG | \
						 CSG_STATUS_UPDATE)
#define CSG_EVT_MASK				(CSG_SYNC_UPDATE | \
						 CSG_IDLE | \
						 CSG_PROGRESS_TIMER_EVENT)
	u32 req;
	u32 ack_irq_mask;

	u32 doorbell_req;
	u32 cs_irq_ack;
	u32 reserved1[2];
	/* CSF v4.6 */
	u64 allow_neural;
	u64 allow_compute;
	u64 allow_fragment;
	u32 allow_other;

#define CSG_EP_REQ_COMPUTE(x)			((x) & GENMASK(7, 0))
#define CSG_EP_REQ_FRAGMENT(x)			(((x) << 8) & GENMASK(15, 8))
#define CSG_EP_REQ_TILER(x)			(((x) << 16) & GENMASK(19, 16))
#define CSG_EP_REQ_PRIORITY(x)			(((x) << 28) & GENMASK(31, 28))
#define CSG_EP_REQ_PRIORITY_MASK		GENMASK(31, 28)
#define CSG_EP_REQ_PRIORITY_GET(x)		(((x) & GENMASK(31, 28)) >> 28)
	u32 endpoint_req;
	/* CSF v4.6 */
#define CSG_EP_REQ_NEURAL(x) \
	(((unsigned long long)(x) << 32) & GENMASK_ULL(39, 32))
#define CSG_EP_REQ_COMP_PRI_THRESHOLD(x) \
	(((unsigned long long)(x) << 40) & GENMASK_ULL(47, 40))
#define CSG_EP_REQ_COMP_PRI_RATIO(x) \
	(((unsigned long long)(x) << 48) & GENMASK_ULL(51, 48))
	u64 endpoint_req2;
	u64 suspend_buf;
	u64 protm_suspend_buf;
	u32 config;
	u32 iter_trace_config;
	u32 reserved3[2];
	/* CSF v3.10 */
	u64 dvs_buf;
};

struct panthor_csf_fw_csg_output_iface {
	u32 ack;
	u32 reserved1;
	u32 doorbell_ack;
	u32 cs_irq_req;
	u32 status_endpoint_current;
	u32 status_endpoint_req;

#define CSG_STATUS_STATE_IS_IDLE		BIT(0)
	u32 status_state;
	/* CSF v1.5 */
#define CSG_PROG_TMR_ST_TIMEOUT_SRC_MASK	GENMASK(2, 0)
#define   CSG_PROG_TMR_ST_TIMEOUT_SRC_COMPUTE	0
#define   CSG_PROG_TMR_ST_TIMEOUT_SRC_FRAGMENT	1
#define   CSG_PROG_TMR_ST_TIMEOUT_SRC_TILER	2
	u32 progress_timer_state;
};

struct panthor_csf_fw_global_control_iface {
#define CSF_IFACE_VERSION(major, minor, patch)	\
	(((major) << 24) | ((minor) << 16) | (patch))
#define CSF_IFACE_VERSION_MAJOR(v)		((v) >> 24)
#define CSF_IFACE_VERSION_MINOR(v)		(((v) >> 16) & 0xff)
#define CSF_IFACE_VERSION_PATCH(v)		((v) & 0xffff)
	u32 version;
	u32 features;
	u32 input_va;
	u32 output_va;
	u32 group_num;
	u32 group_stride;
#define GLB_PERFCNT_FW_SIZE(x) ((((x) >> 16) << 8))
#define GLB_PERFCNT_HW_SIZE(x) (((x) & GENMASK(15, 0)) << 8)
	u32 perfcnt_size;
#define GLB_INSTR_FEATURES_OFFSET_UPDATE_RATE(x)	((x) & GENMASK(3, 0))
#define GLB_INSTR_FEATURES_EVENT_SIZE_MAX(x)		(((x) & GENMASK(7, 4)) >> 4)
	u32 instr_features;
#define PERFCNT_FEATURES_MD_SIZE(x) (((x) & GENMASK(3, 0)) << 8)
	u32 perfcnt_features;
};

struct panthor_csf_fw_global_input_iface {
#define GLB_HALT				BIT(0)
#define GLB_CFG_PROGRESS_TIMER			BIT(1)
#define GLB_CFG_ALLOC_EN			BIT(2)
#define GLB_CFG_POWEROFF_TIMER			BIT(3)
#define GLB_PROTM_ENTER				BIT(4)
#define GLB_PERFCNT_ENABLE			BIT(5)
#define GLB_PERFCNT_SAMPLE			BIT(6)
#define GLB_COUNTER_EN				BIT(7)
#define GLB_PING				BIT(8)
#define GLB_FWCFG_UPDATE			BIT(9)
#define GLB_IDLE_ENABLE				BIT(10)
#define GLB_SLEEP				BIT(12)
	/* CSF v4.0 */
#define GLB_STATE_MASK				GENMASK(14, 12)
#define   GLB_STATE_ACTIVE			0
#define   GLB_STATE_HALT			1
#define   GLB_STATE_SLEEP			2
#define   GLB_STATE_SUSPEND			3
#define   GLB_STATE(x)				(((x) << 12) & GLB_STATE_MASK)
#define   GLB_STATE_GET(x)			(((x) & GLB_STATE_MASK) >> 12)
	/* CSF v4.6 */
#define GLB_YIELD_ENABLE			BIT(15)
	/* CSF v1.5 */
#define GLB_CFG_EVICTION_TIMER			BIT(16)

#define GLB_PROTM_EXIT				BIT(23)
#define GLB_PERFCNT_THRESHOLD			BIT(24)
#define GLB_PERFCNT_OVERFLOW			BIT(25)
#define GLB_IDLE				BIT(26)
#define GLB_DBG_CSF				BIT(30)
#define GLB_DBG_HOST				BIT(31)
#define GLB_REQ_MASK				GENMASK(10, 0)
#define GLB_EVT_MASK				GENMASK(27, 20)
	u32 req;
	u32 ack_irq_mask;
	u32 doorbell_req;
	u32 reserved1;
	u32 progress_timer;
#define GLB_TIMER_VAL(x)			((x) & GENMASK(30, 0))
#define GLB_TIMER_SOURCE_GPU_COUNTER		BIT(31)
	u32 poweroff_timer;
	u64 core_en_mask;
	u32 reserved2;
	u32 perfcnt_as;
	u64 perfcnt_base;
	u32 perfcnt_extract;
	u32 reserved3[3];
#define GLB_PERFCNT_CONFIG_SIZE(x) ((x) & GENMASK(7, 0))
#define GLB_PERFCNT_CONFIG_SET(x) (((x) & GENMASK(1, 0)) << 8)
#define GLB_PERFCNT_METADATA_ENABLE BIT(10)
	u32 perfcnt_config;
	u32 perfcnt_csg_select;
	u32 perfcnt_fw_enable;
	u32 perfcnt_csg_enable;
	u32 perfcnt_csf_enable;
	u32 perfcnt_shader_enable;
	u32 perfcnt_tiler_enable;
	u32 perfcnt_mmu_l2_enable;
	u32 perfcnt_neural_enable;
	u32 reserved4[7];
	u32 idle_timer;
	/* CSF v1.4 */
#define GLB_TIMER_CFG_NO_MODIFIER		BIT(0)
#define GLB_IDLE_TIMER_CFG_IDLE_MODE_MASK	GENMASK(11, 8)
#define   GLB_IDLE_TIMER_CFG_MODE_REPORT	0
#define   GLB_IDLE_TIMER_CFG_MODE_SET(x)	(((x) << 8) & GENMASK(11, 8))
#define   GLB_IDLE_TIMER_CFG_MODE_GET(x)	(((x) & GENMASK(11, 8)) >> 8)
#define GLB_IDLE_TIMER_CFG_SLEEP_ON_IDLE	BIT(9)
	u32 idle_timer_config;
	u32 pwroff_timer_config;
	/* CSF v1.5 */
	u32 reserved5;
	u32 glb_eviction_timer;
	u32 glb_eviction_timer_config;
};

struct panthor_csf_fw_global_output_iface {
#define GLB_FATAL		BIT(27)
	u32 ack;
	u32 reserved1;
	u32 doorbell_ack;
	u32 reserved2;
	/* CSF v1.4 */
	u32 fatal_status;
	u32 perfcnt_status;
	u32 perfcnt_insert;
	u32 reserved4;
	u64 fatal_info;
};

/**
 * struct panthor_csf_fw_cs_iface - Firmware command stream slot interface
 */
struct panthor_csf_fw_cs_iface {
	/**
	 * @control: Command stream slot control interface.
	 *
	 * Used to expose command stream slot properties.
	 *
	 * This interface is read-only.
	 */
	struct panthor_csf_fw_cs_control_iface *control;

	/**
	 * @input: Command stream slot input interface.
	 *
	 * Used for host updates/events.
	 */
	struct panthor_csf_fw_cs_input_iface *input;

	/**
	 * @output: Command stream slot output interface.
	 *
	 * Used for FW updates/events.
	 *
	 * This interface is read-only.
	 */
	const struct panthor_csf_fw_cs_output_iface *output;
};

/**
 * struct panthor_csf_fw_csg_iface - Firmware command stream group slot interface
 */
struct panthor_csf_fw_csg_iface {
	/**
	 * @control: Command stream group slot control interface.
	 *
	 * Used to expose command stream group slot properties.
	 *
	 * This interface is read-only.
	 */
	const struct panthor_csf_fw_csg_control_iface *control;

	/**
	 * @input: Command stream slot input interface.
	 *
	 * Used for host updates/events.
	 */
	struct panthor_csf_fw_csg_input_iface *input;

	/**
	 * @output: Command stream group slot output interface.
	 *
	 * Used for FW updates/events.
	 *
	 * This interface is read-only.
	 */
	const struct panthor_csf_fw_csg_output_iface *output;
};

/**
 * struct panthor_csf_fw_global_idle_timer - Idle timer state.
 */
struct panthor_csf_fw_global_idle_timer {
	/**
	 * @lock: Mutex protecting changes of idle_timer.
	 */
	struct mutex lock;

	/**
	 * @value_ns: Value for panthor_csf_fw_global_input_iface->idle_timer in nanoseconds.
	 */
	u64 value_ns;
};

/**
 * struct panthor_csf_fw_global_iface - Firmware global interface
 */
struct panthor_csf_fw_global_iface {
	/**
	 * @control: Command stream group slot control interface.
	 *
	 * Used to expose global FW properties.
	 *
	 * This interface is read-only.
	 */
	const struct panthor_csf_fw_global_control_iface *control;

	/**
	 * @input: Global input interface.
	 *
	 * Used for host updates/events.
	 */
	struct panthor_csf_fw_global_input_iface *input;

	/**
	 * @input_idle_timer: Idle timer state.
	 */
	struct panthor_csf_fw_global_idle_timer input_idle_timer;

	/**
	 * @progress_timer_kcycles: Value for input->progress_timer in units of 1024 cycles.
	 */
	u32 progress_timer_kcycles;

	/**
	 * @pwroff_timer_us: Value for input->poweroff_timer in microseconds.
	 */
	u64 pwroff_timer_us;

	/**
	 * @output: Global output interface.
	 *
	 * Used for FW updates/events.
	 *
	 * This interface is read-only.
	 */
	const struct panthor_csf_fw_global_output_iface *output;
};

/**
 * struct panthor_csf_fw_iface - FW interfaces
 */
struct panthor_csf_fw_iface {
	/** @global: Global interface. */
	struct panthor_csf_fw_global_iface global;

	/** @groups: Group slot interfaces. */
	struct panthor_csf_fw_csg_iface groups[MAX_CSGS];

	/** @streams: Command stream slot interfaces. */
	struct panthor_csf_fw_cs_iface streams[MAX_CSGS][MAX_CS_PER_CSG];
};

struct panthor_csf_fw_global_iface *
panthor_csf_fw_get_glb_iface(struct panthor_device *ptdev);

struct panthor_csf_fw_csg_iface *
panthor_csf_fw_get_csg_iface(struct panthor_device *ptdev, u32 csg_slot);

struct panthor_csf_fw_cs_iface *
panthor_csf_fw_get_cs_iface(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot);

int panthor_csf_fw_csg_wait_acks(struct panthor_device *ptdev, u32 csg_id, u32 req_mask,
			     u32 *acked, u32 timeout_ms, u32 csg_suspend_id_bm);

int panthor_csf_fw_glb_wait_acks(struct panthor_device *ptdev, u32 req_mask, u32 *acked,
			     u32 timeout_ms);
#endif
