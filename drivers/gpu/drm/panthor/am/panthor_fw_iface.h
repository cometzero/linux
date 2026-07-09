/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */

#ifndef __PANTHOR_AM_FW_IFACE_H__
#define __PANTHOR_AM_FW_IFACE_H__

#include <linux/types.h>
#include <linux/spinlock.h>

struct panthor_kernel_bo;

#define CS_USER_INPUT_BLOCK_SIZE 0x40

#define MAX_CSGS				4096
#define MAX_CS_PER_CSG                          32

#define MAX_DOORBELLS				64

/**
 * struct panthor_am_fw_binary_hdr - Firmware binary header.
 */
struct panthor_am_fw_binary_hdr {
	/** @magic: Magic value to check binary validity. */
	u32 magic;
#define CSF_FW_BINARY_HEADER_MAGIC		0xc3f13a6e

	/** @padding1: MBZ */
	u32 padding1;

	/** @minor: Minor FW version. */
	u8 minor;

	/** @major: Major FW version. */
	u8 major;
#define CSF_FW_BINARY_HEADER_MAJOR_MAX		0

	/** @padding2: MBZ. */
	u16 padding2;

	/** @version_hash: FW version hash. */
	u32 version_hash;

	/** @size: FW binary size. */
	u32 size;
};

struct panthor_am_fw_ringbuf_input_iface {
	u64 insert;
	u64 extract;
};

#define CS_USER_OUTPUT_BLOCK_SIZE 0x40

struct panthor_am_fw_ringbuf_output_iface {
	u64 extract;
};

struct panthor_am_fw_cs_control_iface {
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

#define CS_KERNEL_INPUT_BLOCK_SIZE 0x80

struct panthor_am_fw_cs_input_iface {
#define CS_EXTRACT_EVENT			BIT(4)

#define CS_TILER_OOM				BIT(26)
#define CS_PROTM_PENDING			BIT(27)
#define CS_FATAL				BIT(30)
#define CS_FAULT				BIT(31)
#define CS_REQ_MASK				(CS_STATE_MASK | \
						 CS_EXTRACT_EVENT)
#define CS_EVT_MASK				(CS_TILER_OOM | \
						 CS_PROTM_PENDING | \
						 CS_FATAL | \
						 CS_FAULT)
	u32 req;

	u32 reserved1[2];
	u32 ack_irq_mask;
	u64 ringbuf_base;
	u32 ringbuf_size;
	u32 reserved2;
	u64 heap_start;
	u64 heap_end;
	u64 ringbuf_input;
	u64 ringbuf_output;
#define CS_INSTR_CONFIG_EVENT_SIZE(x)		((x << 4) & GENMASK(7, 4))
#define CS_INSTR_CONFIG_EVENT_STATE(x)		((x << 16) & GENMASK(23, 16))
	u32 instr_config;
	u32 instrbuf_size;
	u64 instrbuf_base;
	u64 instrbuf_offset_ptr;
};

#define CS_KERNEL_OUTPUT_BLOCK_SIZE 0x100

struct panthor_am_fw_cs_output_iface {
	u32 ack;
	u32 reserved1[15];
	u64 status_cmd_ptr;

#define CS_STATUS_WAIT_SB_MASK			GENMASK(15, 0)
#define CS_STATUS_WAIT_SB_SRC_SHIFT		16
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
	u64 status_wait_sync_offset;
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

#define CSG_INPUT_BLOCK_SIZE 0x100

struct panthor_am_fw_csg_input_iface {
#define CSG_STATE_MASK				GENMASK(2, 0)
#define CSG_STATE_TERMINATE			0
#define CSG_STATE_START				1
#define CSG_STATE_SUSPEND			2
#define CSG_STATE_RESUME			3
#define CSG_STATUS_UPDATE			BIT(5)
#define CSG_SAMPLE_SYNC_BLK_CNT			BIT(6)
#define CSG_SET_PRIORITY_UPDATE			BIT(7)
#define CSG_LOAD_JASID				BIT(26)
#define CSG_PROTM_PREPARE			BIT(27)
#define CSG_SYNC_UPDATE				BIT(28)
#define CSG_PROGRESS_TIMER_EVENT		BIT(31)
#define CSG_REQ_MASK				(CSG_STATE_MASK | \
						 CSG_STATUS_UPDATE)
#define CSG_EVT_MASK				(CSG_SYNC_UPDATE | \
						 CSG_LOAD_JASID | \
						 CSG_PROGRESS_TIMER_EVENT | \
						 CSG_PROTM_PREPARE)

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
	u32 reserved2;
#define CSG_EP_REQ_COMPUTE(x)			((x) & GENMASK(7, 0))
#define CSG_EP_REQ_FRAGMENT(x)			(((x) << 8) & GENMASK(15, 8))
#define CSG_EP_REQ_TILER(x)			(((x) << 16) & GENMASK(19, 16))
#define CSG_EP_REQ_NEURAL(x) \
	(((unsigned long long)(x) << 32) & GENMASK_ULL(39, 32))
#define CSG_EP_REQ_COMP_PRI_THRESHOLD(x) \
	(((unsigned long long)(x) << 40) & GENMASK_ULL(47, 40))
#define CSG_EP_REQ_COMP_PRI_RATIO(x) \
	(((unsigned long long)(x) << 48) & GENMASK_ULL(51, 48))
	u64 endpoint_req;
	u32 reserved3[4];

#define CSG_CONFIG_PRIORITY(x)				((x) & GENMASK(3, 0))
#define CSG_CONFIG_CSG_SET_ID(x)			((x << 4) & GENMASK(15, 4))
#define CSG_CONFIG_CTX_ID(x)				((x << 16) & GENMASK(27, 16))
#define CSG_CONFIG_NUM_CS(x)				((x << 28) & GENMASK(31, 28))
	u32 config;
	u32 iter_trace_config;
#define CSG_EP_TASK_LIMIT_FRAGMENT_LIMIT(x)	((x) & GENMASK(7, 0))
	u32 ep_task_limit;
	u32 padding;
	/* CSF v3.10 */
	u64 dvs_buf;
};

#define CSG_OUTPUT_BLOCK_SIZE 0x100

struct panthor_am_fw_csg_output_iface {
	u32 ack;
	u32 empty_status;
	u32 doorbell_ack;
	u32 cs_irq_req;
	u32 status_endpoint_current;
	u32 status_endpoint_req;

	u32 reserved;
	/* CSF v1.5 */
#define CSG_PROG_TMR_ST_TIMEOUT_SRC_MASK	GENMASK(2, 0)
#define   CSG_PROG_TMR_ST_TIMEOUT_SRC_COMPUTE	0
#define   CSG_PROG_TMR_ST_TIMEOUT_SRC_FRAGMENT	1
#define   CSG_PROG_TMR_ST_TIMEOUT_SRC_TILER	2
	u32 progress_timer_state;
#define CSG_GPU_SUSPEND_INFO_SUSPENDED_MASK	BIT(0)
	u32 gpu_suspend_info;
	u32 load_as_config;
};

struct panthor_am_fw_global_control_iface {
#define CSF_IFACE_VERSION(major, minor, patch)	\
	(((major) << 24) | ((minor) << 16) | (patch))
#define CSF_IFACE_VERSION_GET(v)		((v) & GENMASK(30, 0))
#define CSF_IFACE_VERSION_FW_TYPE(v)	((v) >> 32)
#define CSF_IFACE_VERSION_COMPAT(v)		(((v) >> 31) & 1)
#define CSF_IFACE_VERSION_MAJOR(v)		(((v) & GENMASK(30, 24)) >> 24)
#define CSF_IFACE_VERSION_MINOR(v)		(((v) & GENMASK(23, 16)) >> 16)
#define CSF_IFACE_VERSION_PATCH(v)		((v) & GENMASK(15, 0))
	u64 version;
	u32 features;
	u32 reserved1;
	u32 cs_features;
#define GLB_INSTR_FEATURES_OFFSET_UPDATE_RATE(x)	((x) & GENMASK(3, 0))
#define GLB_INSTR_FEATURES_EVENT_SIZE_MAX(x)		(((x) & GENMASK(7, 4)) >> 4)
	u32 instr_features;
#define PERFCNT_FEATURES_MD_SIZE(x) (((x) & GENMASK(3, 0)) << 8)
	u32 perfcnt_features;
#define GLB_PERFCNT_FW_SIZE(x) ((((x) >> 16) << 8))
	u32 perfcnt_size;
	u32 group_num;
	u32 cs_num;
	u32 reserved2[2];
	u32 input_va;
	u32 reserved3;
	u32 input_size;
	u32 reserved4;
	u32 output_va;
	u32 reserved5;
	u32 output_size;
	u32 reserved6;
	u32 user_output_va;
	u32 reserved7;
	u32 user_output_size;
	u32 reserved8;
	u32 csg_cs_input_array_va;
	u32 reserved9;
	u32 csg_cs_input_array_elem_size;
	u32 csg_cs_input_array_elem_stride;
	u32 csg_cs_output_array_va;
	u32 reserved10;
	u32 csg_cs_output_array_elem_size;
	u32 csg_cs_output_array_elem_stride;
	u32 csg_user_input_array_va;
	u32 reserved11;
	u32 csg_user_input_array_elem_size;
	u32 csg_user_input_array_elem_stride;
	u32 csg_user_output_array_va;
	u32 reserved12;
	u32 csg_user_output_array_elem_size;
	u32 csg_user_output_array_elem_stride;
	u32 csg_priv_buf_array_va;
	u32 reserved13;
	u32 csg_priv_buf_array_elem_size;
	u32 csg_priv_buf_array_elem_stride;
	u32 csg_priv_hw_buf_array_va;
	u32 reserved14;
	u32 csg_priv_hw_buf_array_elem_size;
	u32 csg_priv_hw_buf_array_elem_stride;
	u32 csg_protm_priv_buf_array_va;
	u32 reserved15;
	u32 csg_protm_priv_buf_array_elem_size;
	u32 csg_protm_priv_buf_array_elem_stride;
	u32 csg_protm_priv_hw_buf_array_va;
	u32 reserved16;
	u32 csg_protm_priv_hw_buf_array_elem_size;
	u32 csg_protm_priv_hw_buf_array_elem_stride;
	u32 reserved17[8];
	u32 csg_set_input_array_va;
	u32 reserved18;
	u32 csg_set_input_array_elem_size;
	u32 csg_set_input_array_elem_stride;
	u32 reserved19[4];
	u32 csg_set_priv_array_va;
	u32 reserved20;
	u32 csg_set_priv_array_elem_size;
	u32 csg_set_priv_array_elem_stride;
	u32 reserved21[4];
	u32 glb_ctx_input_array_va;
	u32 reserved22;
	u32 glb_ctx_input_array_elem_size;
	u32 glb_ctx_input_array_elem_stride;
	u32 reserved23[4];
	u32 glb_ctx_priv_array_va;
	u32 reserved24;
	u32 glb_ctx_priv_array_elem_size;
	u32 glb_ctx_priv_array_elem_stride;
};

#define TIMER_SOURCE_SYSTEM_TIMESTAMP 0UL
#define TIMER_SOURCE_GPU_COUNTER 1UL

struct panthor_am_fw_global_input_iface {
#define GLB_HALT				BIT(0)
#define GLB_CFG_PROGRESS_TIMER			BIT(1)
#define GLB_CFG_ALLOC_EN			BIT(2)
#define GLB_CFG_POWEROFF_TIMER			BIT(3)
#define GLB_PERFCNT_ENABLE			BIT(5)
#define GLB_PERFCNT_SAMPLE			BIT(6)
#define GLB_COUNTER_EN				BIT(7)
#define GLB_PING				BIT(8)
#define GLB_FWCFG_UPDATE			BIT(9)
#define GLB_IDLE_ENABLE				BIT(10)
#define GLB_ITER_TRACE_ENABLE			BIT(11)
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
#define GLB_EMPTY_REPORTING_EN			BIT(18)
#define GLB_CSG_ROTATION_ENABLE			BIT(19)
#define GLB_PROTM_ENTER				BIT(22)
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
	u32 reserved1[2];
	u32 progress_timer;
#define GLB_TIMER_VAL(x)			((x) & GENMASK(30, 0))
#define GLB_TIMER_SOURCE_GPU_COUNTER		(TIMER_SOURCE_GPU_COUNTER << 31)
	u32 poweroff_timer;
	u64 core_en_mask;
	u32 reserved2[2];
	u64 perfcnt_base;
	u32 perfcnt_extract;
	u32 reserved3[3];
#define GLB_PERFCNT_CONFIG_SIZE(x) ((x) & GENMASK(7, 0))
#define GLB_PERFCNT_CONFIG_SET(x) (((x) & GENMASK(1, 0)) << 8)
#define GLB_PERFCNT_METADATA_ENABLE BIT(10)
#define GLB_PERFCNT_CONFIG_SAMPLE_SIZE(x) (((x >> 8) & GENMASK(15, 0)) << 16)
	u32 perfcnt_config;
	u32 reserved4;
	u32 perfcnt_fw_enable;
	u32 reserved5;
	u32 perfcnt_csf_enable;
	u32 perfcnt_shader_enable;
	u32 perfcnt_tiler_enable;
	u32 perfcnt_mmu_l2_enable;
	u32 perfcnt_neural_enable;
	u32 reserved6[7];
	u32 idle_timer;
	/* CSF v1.4 */
#define GLB_IDLE_TIMER_CFG_NO_MODIFIER		BIT(0)
#define GLB_IDLE_TIMER_CFG_YIELD_ON_IDLE	BIT(8)
#define GLB_IDLE_TIMER_CFG_SLEEP_ON_IDLE	BIT(9)
#define GLB_IDLE_TIMER_CFG_SOI_YOI		(BIT(8) | BIT(9))
#define GLB_IDLE_TIMER_CFG_PROTM_PENDING	BIT(16)
#define GLB_IDLE_TIMER_CFG_SYNC_WAIT_SYSTEM	BIT(17)
	u32 idle_timer_config;
	u32 pwroff_timer_config;
	/* CSF v1.5 */
#define EMPTY_CFG_TIMER_SOURCE_SYSTEM_TS	(TIMER_SOURCE_SYSTEM_TIMESTAMP << 0)
#define EMPTY_CFG_TS_SCALE_LOG2			16
#define EMPTY_CFG_TS_SHIFT			(EMPTY_CFG_TS_SCALE_LOG2 << 1)
	u32 reserved7;
	u32 glb_eviction_timer;
	u32 glb_eviction_timer_config;
	u32 reserved8[2];
	u32 empty_config;
#define GLB_CSG_ROTATION_TIMEOUT_BASE(x) (x & GENMASK(30, 0))
#define GLB_CSG_ROTATION_TIMEOUT_SOURCE(x) ((x << 31) & BIT(31))
	u32 csg_rotation_timer;
#define GLB_CSG_ROTATION_TIMER_CFG_NO_MODIFIER	BIT(0)
	u32 csg_rotation_timer_config;
	u32 reserved9[21];
	u64 csg_blk_db_req;
	u32 reserved10[2];
	u64 csg_blk_irq_ack;
	u32 reserved11[58];
	u64 csg_db_req[64];
	u64 csg_irq_ack[64];
	u64 csg_present[64];
};

struct panthor_am_fw_global_output_iface {
#define GLB_FATAL		BIT(27)
	u32 ack;
	u32 reserved1[3];
	/* CSF v1.4 */
	u32 fatal_status;
	u32 reserved2;
	u32 perfcnt_insert;
	u32 reserved3;
	u64 fatal_info;
#define GLB_EMPTY_CSGS_FLAG_GET(x)	((x) & BIT(0))
	u32 csg_status;
	u32 reserved4[53];
	u64 csg_blk_db_ack;
	u32 reserved5[2];
	u64 csg_blk_irq_req;
	u32 reserved6[58];
	u64 csg_db_ack[64];
	u64 csg_irq_req[64];
};

struct panthor_am_fw_global_user_output_iface {
#define DOORBELL_CONNECTED	BIT(0)
	u32 doorbell_status;
};

/**
 * struct panthor_am_fw_csg_iface - Firmware command stream group slot interface
 */
struct panthor_am_fw_csg_iface {
	/**
	 * @input: Command stream slot input interface.
	 *
	 * Used for host updates/events.
	 */
	struct panthor_am_fw_csg_input_iface *input;

	/**
	 * @output: Command stream group slot output interface.
	 *
	 * Used for FW updates/events.
	 *
	 * This interface is read-only.
	 */
	const struct panthor_am_fw_csg_output_iface *output;

	/** @obj: Pointer to the GEM object providing physical backing for the CSG interface. */
	struct drm_gem_object *obj;
};

struct panthor_am_fw_csg_set_input_iface {
#define CSG_SET_CONFIG_PRIORITY_MASK	GENMASK(7, 0)
	u32 csg_set_config;
	u32 reserved;
};

/**
 * struct panthor_am_fw_global_idle_timer - Idle timer state.
 */
struct panthor_am_fw_global_idle_timer {
	/**
	 * @lock: Mutex protecting changes of idle_timer.
	 */
	struct mutex lock;

	/**
	 * @enabled: True if enabling idle timer has requested.
	 *
	 * It doesn't guarantee the acknowledgment by FW.
	 */
	bool enabled;

	/**
	 * @value_ns: Value for panthor_am_fw_global_input_iface->idle_timer in nanoseconds.
	 */
	u64 value_ns;
};

/**
 * struct panthor_am_fw_global_iface - Firmware global interface
 */
struct panthor_am_fw_global_iface {
	/**
	 * @control: Command stream group slot control interface.
	 *
	 * Used to expose global FW properties.
	 *
	 * This interface is read-only.
	 */
	const struct panthor_am_fw_global_control_iface *control;

	/**
	 * @input: Global input interface.
	 *
	 * Used for host updates/events.
	 */
	struct panthor_am_fw_global_input_iface *input;

	/**
	 * @input_idle_timer: Idle timer state.
	 */
	struct panthor_am_fw_global_idle_timer input_idle_timer;

	/**
	 * @progress_timer_kcycles: Value for input->progress_timer in units of 1024 cycles.
	 */
	u32 progress_timer_kcycles;

	/**
	 * @pwroff_timer_us: Value for input->poweroff_timer in microseconds.
	 */
	u64 pwroff_timer_us;

	/**
	 * @rotation_timer_us: Value for input->csg_rotation_timer in microseconds.
	 */
	u64 rotation_timer_us;

	/**
	 * @output: Global output interface.
	 *
	 * Used for FW updates/events.
	 *
	 * This interface is read-only.
	 */
	const struct panthor_am_fw_global_output_iface *output;
};

struct panthor_fw_glb_ctx_input_iface {
	u64 sync_buf[32];
	u32 sync_pages_cnt;
	u32 reserved1[3];
};
#endif
