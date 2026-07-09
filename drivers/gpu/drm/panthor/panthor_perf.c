// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora Ltd */
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#include <drm/panthor_drm.h>

#include <linux/bitops.h>
#include <linux/circ_buf.h>
#include <linux/clk-provider.h>
#include <linux/clk.h>
#include <linux/pm_runtime.h>

#include "panthor_device.h"
#include "panthor_fw.h"
#include "panthor_fw_common.h"
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
#include "am/panthor_fw.h"
#include "am/panthor_fw_iface.h"
#else
#include "csf/panthor_fw.h"
#include "csf/panthor_fw_iface.h"
#endif
#include "panthor_gem.h"
#include "panthor_gpu.h"
#include "panthor_hw.h"
#include "panthor_mmu.h"
#include "panthor_perf.h"
#include "panthor_props.h"
#include "panthor_regs.h"
#include "panthor_trace.h"

/**
 * PANTHOR_PERF_EM_BITS - Number of bits in a user-facing enable mask. This must correspond
 *                        to the maximum number of counters available for selection on the newest
 *                        Mali GPUs (128 as of the Mali-Gx15).
 */
#define PANTHOR_PERF_EM_BITS (BITS_PER_TYPE(u64) * 2)

/**
 * PANTHOR_CTR_TIMESTAMP_LO - The first architecturally mandated counter of every block type
 *                            contains the low 32-bits of the TIMESTAMP value.
 */
#define PANTHOR_CTR_TIMESTAMP_LO (0)

/**
 * PANTHOR_CTR_TIMESTAMP_HI - The register offset containinig the high 32-bits of the TIMESTAMP
 *                            value.
 */
#define PANTHOR_CTR_TIMESTAMP_HI (1)

/**
 * PANTHOR_CTR_PRFCNT_EN - The register offset containing the enable mask for the enabled counters
 *                         that were written to memory.
 */
#define PANTHOR_CTR_PRFCNT_EN (2)

/**
 * PANTHOR_HEADER_COUNTERS - The first four counters of every block type are architecturally
 *                           defined to be equivalent. The fourth counter is always reserved,
 *                           and should be zero and as such, does not have a separate define.
 *
 *                           These are the only four counters that are the same between different
 *                           blocks and are consistent between different architectures.
 */
#define PANTHOR_HEADER_COUNTERS (4)

/**
 * PANTHOR_CTR_SAMPLE_REASON - The metadata block has a single value in position three which
 *                             indicates the reason a sample was taken.
 */
#define PANTHOR_CTR_SAMPLE_REASON (3)

/**
 * PANTHOR_HW_COUNTER_SIZE - The size of a hardware counter in the FW ring buffer.
 */
#define PANTHOR_HW_COUNTER_SIZE (sizeof(u32))

/**
 * PANTHOR_PERF_RINGBUF_SLOTS_MIN - The minimum permitted number of slots in the Panthor perf
 *                                  ring buffer.
 */
#define PANTHOR_PERF_RINGBUF_SLOTS_MIN (16)

/**
 * PANTHOR_PERF_RINGBUF_SLOTS_MAX - The maximum permitted number of slots in the Panthor perf
 *                                  ring buffer.
 */
#define PANTHOR_PERF_RINGBUF_SLOTS_MAX (256)

/**
 * PANTHOR_PERF_PERIODIC_MIN_SAMPLE_NS - The minimum interval between two samples, in nanoseconds.
 *                                       This corresponds to a 10 kHz sampling rate.
 */
#define PANTHOR_PERF_PERIODIC_MIN_SAMPLE_NS (100 * NSEC_PER_USEC)

/**
 * PANTHOR_PERF_WATCHDOG_INTERVAL_NS - The watchdog timer interval.
 */
#define PANTHOR_PERF_WATCHDOG_INTERVAL_NS (500 * NSEC_PER_MSEC)

static unsigned int perf_ringbuf_slots = 32;

static int perf_ringbuf_slots_set(const char *val, const struct kernel_param *kp)
{
	unsigned int slots;
	int ret = kstrtouint(val, 0, &slots);

	if (ret)
		return ret;

	if (!is_power_of_2(slots))
		return -EINVAL;

	return param_set_uint_minmax(val, kp, 16, 256);
}

static const struct kernel_param_ops perf_ringbuf_ops = {
	.set = perf_ringbuf_slots_set,
	.get = param_get_uint,
};
module_param_cb(perf_ringbuf_slots, &perf_ringbuf_ops, &perf_ringbuf_slots, 0400);
MODULE_PARM_DESC(perf_ringbuf_slots,
		 "Power of two slots allocated for the Panthor perf kernel-FW ringbuffer");

enum panthor_perf_session_state {
	/**
	 * @PANTHOR_PERF_SESSION_STOPPED: The session is currently stopped, and needs to go
	 *				    through @PANTHOR_PERF_SESSION_STARTING to become
	 *				    active.
	 */
	PANTHOR_PERF_SESSION_STOPPED = 0,

	/** @PANTHOR_PERF_SESSION_STARTING: The session has not yet been started and is in the
	 *				    process of handling the clearing sample.
	 */
	PANTHOR_PERF_SESSION_STARTING,

	/** @PANTHOR_PERF_SESSION_ACTIVE: The session is active and can be used for sampling. */
	PANTHOR_PERF_SESSION_ACTIVE,

	/** @PANTHOR_PERF_SESSION_STOPPING: The session is currently stopping. After emitting the
	 *				    next sample, it will transition to inactive.
	 */
	PANTHOR_PERF_SESSION_STOPPING,
};

struct panthor_perf_enable_masks {
	/**
	 * @mask: Array of bitmasks indicating the counters userspace requested, where
	 *        one bit represents a single counter. Used to build the firmware configuration
	 *        and ensure that userspace clients obtain only the counters they requested.
	 */
	unsigned long mask[DRM_PANTHOR_PERF_BLOCK_MAX][BITS_TO_LONGS(PANTHOR_PERF_EM_BITS)];
};

struct panthor_perf_counter_block {
	struct drm_panthor_perf_block_header header;
	u64 counters[];
};

/*
 * enum sample_reason - The reason for the sample provided by FW.
 */
enum sample_reason {
	/**
	 * @SAMPLE_REASON_NONE: This sample reason is emitted in the following cases:
	 *			1. When the sample was requested by the user.
	 *			2. When the sample was due to a block-level power state transition.
	 *			3. As a transition from a non-counting region, like the ones
	 *			   indicated by @SAMPLE_REASON_BEFORE_PROTM,
	 *			   @SAMPLE_REASON_BEFORE_HALT and @SAMPLE_REASON_BEFORE_SUSPEND.
	 *			Cases 1 and 3 differ by the sample reason transitions: the former
	 *			will have a @SAMPLE_REASON_NONE followed by a @SAMPLE_REASON_NONE,
	 *			whereas the latter will have one of the mentioned non-counting
	 *			region states followed by the @SAMPLE_REASON_NONE. Case 2 differs
	 *			by having the PRFCNT_EN change from its previous value to zero.
	 */
	SAMPLE_REASON_NONE,

	/**
	 * @SAMPLE_REASON_BEFORE_PROTM: The sample was emitted right before the GPU transitions to
	 *				protected mode, in order to preserve all previous counter
	 *				data.
	 */
	SAMPLE_REASON_BEFORE_PROTM,

	/**
	 * @SAMPLE_REASON_BEFORE_HALT: The sample was emitted right before the MCU transitions to
	 *			       a HALTed state.
	 */
	SAMPLE_REASON_BEFORE_HALT,

	/**
	 * @SAMPLE_REASON_BEFORE_SLEEP: The sample was emitted right before the MCU transitions to
	 *                              a SLEEPing state.
	 */
	SAMPLE_REASON_BEFORE_SLEEP,

	/**
	 * @SAMPLE_REASON_BEFORE_SUSPEND: The sample was emitted right before the MCU transitions
	 *				  to a SUSPENDed state.
	 */
	SAMPLE_REASON_BEFORE_SUSPEND,

	/**
	 * @SAMPLE_REASON_BEFORE_YIELD: The sample was emitted right before the AM yields the
	 *				access window.
	 */
	SAMPLE_REASON_BEFORE_YIELD,

	/**
	 * @SAMPLE_REASON_AFTER_WARM_BOOT: The sample was emitted right after a successful warm
	 *				   boot.
	 */
	SAMPLE_REASON_AFTER_WARM_BOOT,
};

struct panthor_perf_session {
	/** @state_wq: Wait queue for state transitions driven by the sampling path. */
	wait_queue_head_t state_wq;

	spinlock_t state_lock;

	/**
	 * @state: Current session state, used to guard from invalid user requests. Protected
	 *          by the @state_lock
	 */
	enum panthor_perf_session_state state;

	/**
	 * @overflow: A FW ring buffer overflow affects this session. Can only be cleared
	 *            by stopping and re-starting the session.
	 */
	bool overflow;

	/**
	 * @sample_pending: Whether the session is waiting for a sample. Only valid for
	 *                  manual sessions. Stop and start samples are inferred from the session
	 *                  state to avoid any confusion.
	 */
	bool sample_pending;

	/**
	 * @user_data: Opaque handle passed in when starting a session, requesting a sample (for
	 *             manual sampling sessions only) and when stopping a session. This handle
	 *             allows the disambiguation of a sample in the ringbuffer.
	 */
	u64 user_data;

	/**
	 * @accum_idx: The last insert index indicates whether the current sample
	 *                   needs zeroing before accumulation. This is used to disambiguate
	 *                   between accumulating into an intermediate slot in the user ring buffer
	 *                   and zero-ing the buffer before copying data over.
	 */
	u32 accum_idx;

	/**
	 * @sample_freq_ns: Requested period between subsequent sample requests. Zero indicates that
	 *                  userspace will be responsible for requesting samples.
	 */
	u64 sample_freq_ns;

	/**
	 * @computed_interval_ns: The best interval that can be achieved given the currently
	 *                        configured sessions. This will be rounded down to the nearest
	 *                        granule of the lowest sampling period across all sessions,
	 *                        corresponding to the same or higher frequency than the user
	 *                        requested.
	 */
	u64 computed_interval_ns;

	/**
	 * @last_sample_time: The CPU-side time the last sample was taken, used to compute the
	 *                    deadline for the next periodic sample. Obtained from a monotonic
	 *                    raw clock.
	 */
	u64 last_sample_time;

	/** @sample_start_ns: Sample request time, obtained from a monotonic raw clock. */
	u64 sample_start_ns;

	/** @sample_start_cycles: Total cycles elapsed for every clock at sample start time. */
	u64 sample_start_cycles[PANTHOR_CLOCKS_DOMAIN_MAX];

	/**
	 * @eventfd: Event file descriptor context used to signal userspace of a new sample
	 *           being emitted.
	 */
	struct eventfd_ctx *eventfd;

	/**
	 * @enabled_counters: This session's requested counters. Note that these cannot change
	 *                    for the lifetime of the session.
	 */
	struct panthor_perf_enable_masks *enabled_counters;

	/** @ringbuf_slots: Slots in the user-facing ringbuffer. */
	size_t ringbuf_slots;

	/** @ring_buf: BO for the userspace ringbuffer. */
	struct drm_gem_object *ring_buf;

	/**
	 * @control_buf: BO for the insert and extract indices.
	 */
	struct drm_gem_object *control_buf;

	/** @control: The mapped insert and extract indices. */
	struct drm_panthor_perf_ringbuf_control *control;

	/** @samples: The mapping of the @ring_buf into the kernel's VA space. */
	u8 *samples;

	/**
	 * @sessions: The list node used by the sampler to track the sessions waiting for a sample.
	 */
	struct list_head sessions;

	/**
	 * @pfile: The panthor file which was used to create a session, used for the postclose
	 *         handling and to prevent a misconfigured userspace from closing unrelated
	 *         sessions.
	 */
	struct panthor_file *pfile;

	/**
	 * @ref: Session reference count. The sample delivery to userspace is asynchronous, meaning
	 *       the lifetime of the session must extend at least until the sample is exposed to
	 *       userspace.
	 */
	struct kref ref;
};

struct panthor_perf_buffer_descriptor {
	/**
	 * @block_size: The size of a single block in the FW ring buffer, equal to
	 *              sizeof(u32) * counters_per_block.
	 */
	size_t block_size;

	/**
	 * @buffer_size: The total size of the buffer, equal to (#hardware blocks +
	 *               #firmware blocks + metadata block) * block_size.
	 */
	size_t buffer_size;

	/**
	 * @available_blocks: Bitmask indicating the blocks supported by the hardware and firmware
	 *                    combination. Note that this can also include blocks that will not
	 *                    be exposed to the user.
	 */
	DECLARE_BITMAP(available_blocks, DRM_PANTHOR_PERF_BLOCK_MAX);
	struct {
		/** @offset: Starting offset of a block of type @type in the FW ringbuffer. */
		size_t offset;

		/** @block_count: Number of blocks of the given @type, starting at @offset. */
		size_t block_count;

		/** @phys_mask: Bitmask of the physically available blocks. */
		u64 phys_mask;

		/** @clock_id: The clock used to derive the cycle count for this block. */
		enum drm_panthor_perf_clock clock_id;
	} blocks[DRM_PANTHOR_PERF_BLOCK_MAX];
};

/**
 * struct clk_diff - Record of a clock rate change. Putting multiple such records together
 *                   enables estimating the number of cycles elapsed during a given sample,
 *                   even around multiple DVFS transitions.
 */
struct clk_diff {
	/**
	 * @prev_freq: The previous frequency the clock was operating at. Used for cases where
	 *             the amount of history is not sufficient to ensure that the cycle count
	 *             can be accurately estimated.
	 */
	u64 prev_freq;

	/** @curr_freq: The frequency the clock is changing to. */
	u64 curr_freq;

	/** @ts: Time at which the change started. */
	ktime_t ts;

	/** @cycles_elapsed: Total cycles elapsed at the time of rate change. */
	u64 cycles_elapsed;
};

/**
 * MAX_CLK_DIFFS - Maximum number of clock rate change history items maintained by default.
 */
#define MAX_CLK_DIFFS (1 << 5)

/**
 * struct panthor_perf_sampler - Interface to de-multiplex firmware interaction and handle
 *                               global interactions.
 */
struct panthor_perf_sampler {
	/**
	 * @suspended: Sampler suspended. While suspended, no HW operations can be issued and no
	 *	       FW requests will be acknowledged. However, there may be manual requests
	 *	       that come in during this period, in which case the implementation should
	 *	       still unblock them.
	 */
	atomic_t suspended;

	/** @disabled: The sampler is disabled, and no sampling work can currently be done. */
	atomic_t disabled;

	/** @rb: Kernel BO in the FW AS containing the sample ringbuffer. */
	struct panthor_kernel_bo *rb;

	/**
	 * @sample_slots: Number of slots for samples in the FW ringbuffer. Could be static,
	 *		  but may be useful to customize for low-memory devices.
	 */
	size_t sample_slots;

	/** @em: Combined enable mask for all of the active sessions. */
	struct panthor_perf_enable_masks *em;

	/**
	 * @desc: Buffer descriptor for a sample in the FW ringbuffer. Note that this buffer
	 *        at current time does some interesting things with the zeroth block type. On
	 *        newer FW revisions, the first counter block of the sample is the METADATA block,
	 *        which contains a single value indicating the reason the sample was taken (if
	 *        any). This block must not be exposed to userspace, as userspace does not
	 *        have sufficient context to interpret it. As such, this block type is not
	 *        added to the uAPI, but we still use it in the kernel.
	 */
	struct panthor_perf_buffer_descriptor desc;

	/**
	 * @sample: Pointer to an upscaled and annotated sample that may be emitted to userspace.
	 *          This is used both as an intermediate buffer to do the zero-extension of the
	 *          32-bit counters to 64-bits and as a storage buffer in case the sampler
	 *          requests an additional sample that was not requested by any of the top-level
	 *          sessions (for instance, when changing the enable masks).
	 */
	u8 *sample;

	/**
	 * @prev_sample_reason: The reason the previous sample was taken, used to track
	 *                      system-wide state transitions between invocations of the
	 *                      sample handling.
	 */
	enum sample_reason prev_sample_reason;

	/**
	 * @sampler_lock: Lock used to guard the list of sessions and the sampler configuration.
	 *                In particular, it guards the @session_list and the @em.
	 *
	 */
	struct mutex sampler_lock;

	/** @session_list: List of all sessions. */
	struct list_head session_list;

	/** @pend_lock: Lock used to guard the pending request and suspend/resume timestamps. */
	spinlock_t pend_lock;

	/**
	 * @fw_sample_requested: A FW sample has been requested. Needed to avoid re-requesting
	 *                        a new sample while the current one is on-going, which races with
	 *                        evaluation of the GLB_REQ field and may not emit a sample
	 *                        entirely.
	 */
	bool fw_sample_requested;

	/** @set_config: The set that will be configured onto the hardware. */
	u8 set_config;

	/**
	 * @last_fw_sample_time: The timestamp of the latest FW sample, to be used to set
	 *                       the start timestamp of the subsequent user sample.
	 */
	u64 last_fw_sample_time;

	/** @suspend_time_ns: Timestamp of the last suspend transition. Protected by @pend_lock. */
	u64 suspend_time_ns;

	/** @resume_time_ns: Timestamp of the last resume transition. Protected by @pend_lock. */
	u64 resume_time_ns;

	/** @config_lock: Serialize access to FW configuring. */
	struct mutex config_lock;

	/** @periodic_sampling: Data needed for periodic sampling. */
	struct {
		/**
		 * @periodic_sampling.interval_ns: The interval between successive
		 *                                 timer invocations in nanoseconds.
		 */
		ktime_t interval_ns;

		/**
		 * @periodic_sampling.prev_interval_ns: The interval between successive timer
		 *                                      invocations before a suspend came in.
		 */
		u64 prev_interval_ns;

		/**
		 * @periodic_sampling.timer: High-resolution timer used to request samples.
		 */
		struct hrtimer timer;
	} periodic_sampling;

	/**
	 * @ptdev: Backpointer to the Panthor device, needed to ring the global doorbell and
	 *         interface with FW.
	 */
	struct panthor_device *ptdev;

	/** @sample_workq: Workqueue to handle and accumulate samples. */
	struct workqueue_struct *sample_workq;

	/** @sample_work: Worker to consume available FW samples and expose them to the user. */
	struct work_struct sample_work;

	/**
	 * @clks: Clock cycle estimation data. The structures are independently modifiable under
	 * their own locks to avoid races between the rate notifier triggering and a sample
	 * being taken.
	 */
	struct {
		/**
		 * @enabled_clks: Bitmap of clocks enabled on the current system.
		 */
		DECLARE_BITMAP(enabled_clks, PANTHOR_CLOCKS_DOMAIN_MAX);

		/** @clks.clk: Clock cycle estimation for each of the possible clocks. */
		struct perf_clk_data {
			/** @clks.clk.lock: Lock used to guard the entire sub-structure. */
			spinlock_t lock;

			/** @clks.clk.clk_diffs: Rolling history of clock rate changes. */
			struct clk_diff clk_diffs[MAX_CLK_DIFFS];

			/** @clks.clk.diff_start: First clock rate change in @clk_diffs. */
			u32 diff_start;

			/** @clks.clk.diff_end: Last clock rate change in @clk_diffs. */
			u32 diff_end;

			/**
			 * @clks.clk.nb: Notifier used to receive clock rate change notifications.
			 */
			struct notifier_block nb;
		} clk[PANTHOR_CLOCKS_DOMAIN_MAX];
	} clks;
};

struct panthor_perf {
	/** @next_session: The ID of the next session. */
	u32 next_session;

	/** @session_range: The number of sessions supported at a time. */
	struct xa_limit session_range;

	/**
	 * @sessions: Global map of sessions, accessed by their ID.
	 */
	struct xarray sessions;

	/** @sampler: FW control interface. */
	struct panthor_perf_sampler sampler;
};

static size_t get_annotated_block_size(size_t counters_per_block)
{
	return struct_size_t(struct panthor_perf_counter_block, counters, counters_per_block);
}

static size_t session_get_user_sample_size(const struct drm_panthor_perf_info *const info)
{
	const size_t block_size = get_annotated_block_size(info->counters_per_block);
	const size_t block_nr = info->cshw_blocks + info->fw_blocks +
		info->tiler_blocks + info->memsys_blocks + info->shader_blocks +
		info->neural_blocks;

	return sizeof(struct drm_panthor_perf_sample_header) + (block_size * block_nr);
}

/**
 * PANTHOR_PERF_COUNTERS_PER_BLOCK - On CSF architectures pre-11.x, the number of counters
 * per block was hardcoded to be 64. Arch 11.0 onwards supports the PRFCNT_FEATURES GPU register,
 * which indicates the same information.
 */
#define PANTHOR_PERF_COUNTERS_PER_BLOCK (64)

static void panthor_perf_info_init(struct panthor_device *ptdev)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	struct drm_panthor_perf_info *const perf_info = &ptdev->perf_info;

	if (PERFCNT_FEATURES_MD_SIZE(glb_iface->control->perfcnt_features))
		perf_info->flags |= DRM_PANTHOR_PERF_BLOCK_STATES_SUPPORT;

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PRFCNT_FEATURES))
		perf_info->counters_per_block = PANTHOR_PERF_COUNTERS_PER_BLOCK;
	else {
		u64 features;

		if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER))
			features = gpu_read64(ptdev, GPU_PRFCNT_FEATURES);
		else
			features = gpu_read64(ptdev, DISCOVER_PRFCNT_FEATURES);

		perf_info->counters_per_block = PRFCNT_FEATURES_COUNTER_BLOCK_SIZE(features) /
			PANTHOR_HW_COUNTER_SIZE;
	}

	perf_info->sample_header_size = sizeof(struct drm_panthor_perf_sample_header);
	perf_info->block_header_size = sizeof(struct drm_panthor_perf_block_header);

	if (GLB_PERFCNT_FW_SIZE(glb_iface->control->perfcnt_size))
		perf_info->fw_blocks = 1;

	perf_info->cshw_blocks = 1;
	perf_info->tiler_blocks = 1;

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER))
		perf_info->memsys_blocks = GPU_MEM_FEATURES_L2_SLICES(ptdev->gpu_info.mem_features);
	else {
		u64 l2_features = ptdev->gpu_info.l2_features_hi;

		l2_features = (l2_features << 32) | ptdev->gpu_info.l2_features;
		perf_info->memsys_blocks = GPU_L2_FEATURES_SLICES(l2_features);
	}

	perf_info->shader_blocks = hweight64(ptdev->gpu_info.shader_present);

	if (ptdev->gpu_info.gpu_features & GPU_FEATURES_NX)
		perf_info->neural_blocks = hweight64(ptdev->gpu_info.neural_present);
	else
		perf_info->neural_blocks = 0;

	perf_info->sample_size = session_get_user_sample_size(perf_info);

	if (ptdev->clks.core.clk)
		perf_info->supported_clocks |= BIT(DRM_PANTHOR_PERF_CLOCK_TOPLEVEL);
	if (ptdev->clks.coregroup.clk)
		perf_info->supported_clocks |= BIT(DRM_PANTHOR_PERF_CLOCK_COREGROUP);
	if (ptdev->clks.stacks.clk)
		perf_info->supported_clocks |= BIT(DRM_PANTHOR_PERF_CLOCK_SHADER);
	if (ptdev->clks.neural.clk)
		perf_info->supported_clocks |= BIT(DRM_PANTHOR_PERF_CLOCK_NEURAL);
}

static struct panthor_perf_enable_masks *panthor_perf_create_em(struct panthor_device *ptdev,
		struct drm_panthor_perf_cmd_setup *setup_args)
{
	struct panthor_perf_enable_masks *em __free(kfree) = kmalloc(sizeof(*em), GFP_KERNEL);
	if (!em)
		return ERR_PTR(-ENOMEM);

	bitmap_from_arr64(em->mask[DRM_PANTHOR_PERF_BLOCK_FW],
			setup_args->fw_enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_from_arr64(em->mask[DRM_PANTHOR_PERF_BLOCK_CSHW],
			setup_args->cshw_enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_from_arr64(em->mask[DRM_PANTHOR_PERF_BLOCK_TILER],
			setup_args->tiler_enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_from_arr64(em->mask[DRM_PANTHOR_PERF_BLOCK_MEMSYS],
			setup_args->memsys_enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_from_arr64(em->mask[DRM_PANTHOR_PERF_BLOCK_SHADER],
			setup_args->shader_enable_mask, PANTHOR_PERF_EM_BITS);

	if (ptdev->gpu_info.gpu_features & GPU_FEATURES_NX)
		bitmap_from_arr64(em->mask[DRM_PANTHOR_PERF_BLOCK_NEURAL],
				setup_args->neural_enable_mask, PANTHOR_PERF_EM_BITS);
	else {
		bitmap_zero(em->mask[DRM_PANTHOR_PERF_BLOCK_NEURAL], PANTHOR_PERF_EM_BITS);

		if (setup_args->neural_enable_mask[0] || setup_args->neural_enable_mask[1])
			return ERR_PTR(-EINVAL);
	}

	return no_free_ptr(em);
}

static void panthor_perf_em_add(struct panthor_perf_enable_masks *dst_em,
		const struct panthor_perf_enable_masks *const src_em)
{
	size_t i = 0;

	for (i = DRM_PANTHOR_PERF_BLOCK_FIRST; i <= DRM_PANTHOR_PERF_BLOCK_LAST; i++)
		bitmap_or(dst_em->mask[i], dst_em->mask[i], src_em->mask[i], PANTHOR_PERF_EM_BITS);
}

static u64 session_read_extract_idx(struct panthor_perf_session *session)
{
	/*
	 * Userspace will update their own extract index to indicate that a sample is consumed
	 * from the ringbuffer, and we must ensure we read the latest value.
	 */
	return smp_load_acquire(&session->control->extract_idx);
}

static void session_write_insert_idx(struct panthor_perf_session *session, u64 idx)
{
	/* Userspace needs the insert index to know where to look for the sample. */
	smp_store_release(&session->control->insert_idx, idx);
}

static u64 session_read_insert_idx(struct panthor_perf_session *session)
{
	/*
	 * Userspace is able to write to the insert index, since it is mapped
	 * on the same page as the extract index. This should not happen
	 * in regular operation.
	 */
	return smp_load_acquire(&session->control->insert_idx);
}

static void session_get(struct panthor_perf_session *session)
{
	kref_get(&session->ref);
}

static void session_free(struct kref *ref)
{
	struct panthor_perf_session *session = container_of(ref, typeof(*session), ref);

	if (session->samples && session->ring_buf) {
		struct iosys_map map = IOSYS_MAP_INIT_VADDR(session->samples);

		drm_gem_vunmap(session->ring_buf, &map);
		drm_gem_object_put(session->ring_buf);
	}

	if (session->control && session->control_buf) {
		struct iosys_map map = IOSYS_MAP_INIT_VADDR(session->control);

		drm_gem_vunmap(session->control_buf, &map);
		drm_gem_object_put(session->control_buf);
	}

	kfree(session->enabled_counters);

	eventfd_ctx_put(session->eventfd);

	kfree(session);
}

static void session_put(struct panthor_perf_session *session)
{
	kref_put(&session->ref, session_free);
}

/**
 * session_find - Find a session associated with the given session ID and
 *                panthor_file.
 * @pfile: Panthor file.
 * @perf: Panthor perf.
 * @sid: Session ID.
 *
 * The reference count of a valid session is increased to ensure it does not disappear
 * in the window between the XA lock being dropped and the internal session functions
 * being called.
 *
 * Return: valid session pointer or an ERR_PTR.
 */
static struct panthor_perf_session *session_find(struct panthor_file *pfile,
		struct panthor_perf *perf, u32 sid)
{
	struct panthor_perf_session *session;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "perf", "session_find");

	if (!perf)
		return ERR_PTR(-EINVAL);

	xa_lock(&perf->sessions);
	session = xa_load(&perf->sessions, sid);

	if (!session || xa_is_err(session)) {
		xa_unlock(&perf->sessions);
		return ERR_PTR(-EBADF);
	}

	if (session->pfile != pfile) {
		xa_unlock(&perf->sessions);
		return ERR_PTR(-EINVAL);
	}

	session_get(session);
	xa_unlock(&perf->sessions);

	return session;
}

static u32 compress_enable_mask(u32 counters, const unsigned long *const src)
{
	size_t i;
	u32 result = 0;
	const unsigned long ctr_per_bit = counters / BITS_PER_TYPE(u32);

	for_each_set_bit(i, src, counters) {
		const unsigned long pos = div_u64(i, ctr_per_bit);

		result |= BIT(pos);
	}

	return result;
}

static void expand_enable_mask(u32 em, u32 counters, unsigned long *const dst)
{
	size_t i;
	const unsigned long ctrs_per_bit = counters / BITS_PER_TYPE(u32);
	DECLARE_BITMAP(emb, BITS_PER_TYPE(u32));

	bitmap_from_arr32(emb, &em, BITS_PER_TYPE(u32));

	for_each_set_bit(i, emb, BITS_PER_TYPE(u32))
		bitmap_set(dst, i * ctrs_per_bit, ctrs_per_bit);
}

static enum drm_panthor_perf_block_type
panthor_perf_block_get_type(struct panthor_perf_buffer_descriptor *const desc, size_t offset)
{
	unsigned long type;

	for_each_set_bit(type, desc->available_blocks, DRM_PANTHOR_PERF_BLOCK_MAX) {
		const size_t block_start = desc->blocks[type].offset;
		const size_t block_count = desc->blocks[type].block_count;
		const size_t block_end = desc->blocks[type].offset +
			desc->block_size * block_count;

		if (!block_count)
			continue;

		if ((offset >= block_start) && (offset < block_end))
			return type;
	}

	return DRM_PANTHOR_PERF_BLOCK_MAX;
}

static u32 panthor_perf_block_get_id(struct panthor_perf_buffer_descriptor *const desc,
				     enum drm_panthor_perf_block_type type,
				     size_t offset)
{
	return div_u64(offset - desc->blocks[type].offset, desc->block_size);
}

/**
 * panthor_perf_block_is_available - Check whether the current block instance is available.
 *
 * @desc:   Buffer descriptor
 * @type:   Current block type
 * @offset: Offset into a FW sample
 *
 * Some types of blocks, like shader cores, may be physically sparse: certain cores may be fused
 * off and unavailable to be used. To simplify the handling of the performance counters in hardware,
 * the sample size is determined by the maximum number of available shader cores, not by the current
 * hardware's configuration. This means that a GPU with shader core mask 0b101101 would size its
 * buffer in the same fashion as a GPU with the shader core mask 0b111000. The regions of memory
 * corresponding to the fused off shader cores will be zeroed, so they can be skipped.
 *
 * Return: True if the block instance is available, false otherwise.
 */
static bool panthor_perf_block_is_available(struct panthor_perf_buffer_descriptor *const desc,
					    enum drm_panthor_perf_block_type type,
					    size_t offset)
{
	DECLARE_BITMAP(phys_mask, 64) = { BITMAP_FROM_U64(desc->blocks[type].phys_mask) };
	const u32 id = panthor_perf_block_get_id(desc, type, offset);

	return test_bit(id, phys_mask);
}

static u8 panthor_perf_get_global_block_states(enum sample_reason curr_sample_reason,
					       enum sample_reason prev_sample_reason,
					       u32 enable_mask)
{
	u8 block_states = DRM_PANTHOR_PERF_BLOCK_STATE_UNKNOWN;

	if (curr_sample_reason == SAMPLE_REASON_NONE ||
			curr_sample_reason == SAMPLE_REASON_AFTER_WARM_BOOT) {
		block_states |= DRM_PANTHOR_PERF_BLOCK_STATE_NORMAL |
			 DRM_PANTHOR_PERF_BLOCK_STATE_AVAILABLE;
	}

	if (curr_sample_reason == SAMPLE_REASON_BEFORE_PROTM ||
			prev_sample_reason == SAMPLE_REASON_BEFORE_PROTM)
		block_states |= DRM_PANTHOR_PERF_BLOCK_STATE_PROTECTED;
	else
		block_states |= DRM_PANTHOR_PERF_BLOCK_STATE_NORMAL;

	if (curr_sample_reason == SAMPLE_REASON_BEFORE_HALT ||
			curr_sample_reason == SAMPLE_REASON_BEFORE_SUSPEND ||
			curr_sample_reason == SAMPLE_REASON_BEFORE_SLEEP)
		block_states |= DRM_PANTHOR_PERF_BLOCK_STATE_OFF;

	if (curr_sample_reason == SAMPLE_REASON_BEFORE_YIELD)
		block_states |= DRM_PANTHOR_PERF_BLOCK_STATE_UNAVAILABLE |
				DRM_PANTHOR_PERF_BLOCK_STATE_OFF;
	else
		block_states |= DRM_PANTHOR_PERF_BLOCK_STATE_AVAILABLE;

	return block_states;
}

static u8 panthor_perf_get_instance_block_states(enum drm_panthor_perf_block_type type,
						 u32 enable_mask)
{
	u8 block_states = DRM_PANTHOR_PERF_BLOCK_STATE_UNKNOWN;

	if (type == DRM_PANTHOR_PERF_BLOCK_SHADER ||
			type == DRM_PANTHOR_PERF_BLOCK_NEURAL)
		block_states |= !!enable_mask ? DRM_PANTHOR_PERF_BLOCK_STATE_ON :
			DRM_PANTHOR_PERF_BLOCK_STATE_OFF;
	else
		block_states |= DRM_PANTHOR_PERF_BLOCK_STATE_ON;

	return block_states;
}

struct block_info {
	u32 idx;
	enum drm_panthor_perf_block_type type;
	enum drm_panthor_perf_clock clk;
	size_t counters_per_block;
};

struct sample_data {
	enum sample_reason prev_sample_reason;
	enum sample_reason curr_sample_reason;
	u8 glb_blk_stt;
};

typedef int (*fw_block_callback)(struct panthor_perf_sampler *sampler,
				  u32 *const fw_block, struct panthor_perf_counter_block *host_blk,
				  struct block_info *blk_info, struct sample_data *data);

static void sampler_call_per_fw_block(struct panthor_device *ptdev, u8 *const fw_sample,
				      fw_block_callback cb)
{
	struct panthor_perf *perf = ptdev->perf;
	struct panthor_perf_sampler *sampler = &ptdev->perf->sampler;
	const size_t ann_block_size =
		get_annotated_block_size(ptdev->perf_info.counters_per_block);
	struct sample_data sample_data = {
		.prev_sample_reason = sampler->prev_sample_reason,
		.curr_sample_reason = SAMPLE_REASON_NONE,
	};

	for (size_t fw_off = 0, ann_off = sizeof(struct drm_panthor_perf_sample_header);
			fw_off < sampler->desc.buffer_size;
			fw_off += sampler->desc.block_size)

	{
		struct panthor_perf_counter_block *host_blk =
			(typeof(host_blk))(perf->sampler.sample + ann_off);
		u32 *const fw_blk = (u32 *)(fw_sample + fw_off);
		struct block_info blk_info = { };
		const enum drm_panthor_perf_block_type type =
			panthor_perf_block_get_type(&sampler->desc, fw_off);

		if (type == DRM_PANTHOR_PERF_BLOCK_MAX) {
			drm_err(&ptdev->base,
					"Block misidentified when consuming sample!");
			continue;
		}

		if (!panthor_perf_block_is_available(&sampler->desc, type, fw_off))
			continue;

		blk_info.idx = panthor_perf_block_get_id(&sampler->desc, type, fw_off);
		blk_info.type = type;
		blk_info.clk = sampler->desc.blocks[blk_info.type].clock_id;
		blk_info.counters_per_block = ptdev->perf_info.counters_per_block;

		if (cb(sampler, fw_blk, host_blk, &blk_info, &sample_data))
			ann_off += ann_block_size;
	}

	sampler->prev_sample_reason = sample_data.curr_sample_reason;
}


static int perf_handle_fw_block(struct panthor_perf_sampler *sampler,
				u32 *const fw_blk, struct panthor_perf_counter_block *host_blk,
				struct block_info *blk_info, struct sample_data *data)
{
	const u32 prfcnt_en = fw_blk[PANTHOR_CTR_PRFCNT_EN];

	if (blk_info->type == DRM_PANTHOR_PERF_BLOCK_METADATA) {
		data->curr_sample_reason = fw_blk[PANTHOR_CTR_SAMPLE_REASON];

		data->glb_blk_stt = panthor_perf_get_global_block_states(data->curr_sample_reason,
									 data->prev_sample_reason,
									 prfcnt_en);

		/*
		 * The host must clear the SAMPLE_REASON to acknowledge it has
		 * consumed the sample.
		 */
		fw_blk[PANTHOR_CTR_SAMPLE_REASON] = 0;
		return 0;
	}

	DECLARE_BITMAP(expanded_em, PANTHOR_PERF_EM_BITS) = { 0 };

	expand_enable_mask(prfcnt_en, blk_info->counters_per_block, expanded_em);

	const u8 block_states = data->glb_blk_stt
		| panthor_perf_get_instance_block_states(blk_info->type, prfcnt_en);

	host_blk->header = (struct drm_panthor_perf_block_header) {
		.clock = blk_info->clk,
		.block_idx = blk_info->idx,
		.block_type = blk_info->type,
		.block_states = block_states,
	};
	bitmap_to_arr64(host_blk->header.enable_mask, expanded_em, PANTHOR_PERF_EM_BITS);

	/*
	 * If PRFCNT_EN is zero, the block was not powered on, so it may have had stale
	 * data present in the slot.
	 */
	if (prfcnt_en == 0)
		return 1;

	/*
	 * The four header counters must be treated differently, because they are
	 * not additive. For the fourth, the assignment does not matter, as it
	 * is reserved and should be zero.
	 */
	host_blk->counters[PANTHOR_CTR_TIMESTAMP_LO] = fw_blk[PANTHOR_CTR_TIMESTAMP_LO];
	host_blk->counters[PANTHOR_CTR_TIMESTAMP_HI] = fw_blk[PANTHOR_CTR_TIMESTAMP_HI];
	host_blk->counters[PANTHOR_CTR_PRFCNT_EN] = fw_blk[PANTHOR_CTR_PRFCNT_EN];

	/*
	 * The host must clear PRFCNT_EN to acknowledge it has consumed the sample.
	 */
	fw_blk[PANTHOR_CTR_PRFCNT_EN] = 0;

	const u64 gpu_timestamp = (host_blk->counters[PANTHOR_CTR_TIMESTAMP_HI] << 32) |
		host_blk->counters[PANTHOR_CTR_TIMESTAMP_LO];
	sampler->last_fw_sample_time = gpu_timestamp;

	/*
	 * If PRFCNT_EN is 1, the header counters have been populated but the rest of
	 * the block may be stale.
	 */
	if (prfcnt_en == 1)
		return 1;

	for (size_t k = PANTHOR_HEADER_COUNTERS; k < blk_info->counters_per_block; k++)
		host_blk->counters[k] += fw_blk[k];

	return 1;
}


static int perf_handle_fake_block(struct panthor_perf_sampler *sampler,
				u32 *const fw_blk, struct panthor_perf_counter_block *host_blk,
				struct block_info *blk_info, struct sample_data *data)
{
	const u8 block_states = DRM_PANTHOR_PERF_BLOCK_STATE_OFF |
		DRM_PANTHOR_PERF_BLOCK_STATE_UNAVAILABLE | DRM_PANTHOR_PERF_BLOCK_STATE_NORMAL;

	if (blk_info->type == DRM_PANTHOR_PERF_BLOCK_METADATA) {
		u64 timestamp = ktime_get_raw_ns();

		scoped_guard(spinlock_irqsave, &sampler->pend_lock) {
			if (sampler->resume_time_ns > sampler->suspend_time_ns)
				timestamp = min(timestamp, sampler->resume_time_ns);
			sampler->last_fw_sample_time = timestamp;
		}
		return 0;
	}

	host_blk->header = (struct drm_panthor_perf_block_header) {
		.clock = blk_info->clk,
		.block_idx = blk_info->idx,
		.block_type = blk_info->type,
		.block_states = block_states,
	};
	host_blk->counters[PANTHOR_CTR_TIMESTAMP_LO] =
		lower_32_bits(sampler->last_fw_sample_time);
	host_blk->counters[PANTHOR_CTR_TIMESTAMP_HI] =
		upper_32_bits(sampler->last_fw_sample_time);

	return 1;
}

static void panthor_perf_handle_fake_samples(struct panthor_device *ptdev)
{
	sampler_call_per_fw_block(ptdev, NULL, perf_handle_fake_block);
}

static void panthor_perf_handle_fw_sample(struct panthor_device *ptdev, u8 *const fw_sample)
{
	sampler_call_per_fw_block(ptdev, fw_sample, perf_handle_fw_block);
}

static void panthor_perf_handle_fw_samples(struct panthor_device *ptdev, u32 extract_idx,
					   u32 insert_idx)
{
	struct panthor_perf_sampler *sampler = &ptdev->perf->sampler;
	u32 i;

	trace_panthor_device_generic_work_guard(ptdev, "perf", "handle_sample");

	for (i = extract_idx; i != insert_idx; i++) {
		u32 slot = i % sampler->sample_slots;
		u8 *fw_sample = (u8 *)sampler->rb->kmap + slot * sampler->desc.buffer_size;

		panthor_perf_handle_fw_sample(ptdev, fw_sample);
	}
}

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
static size_t panthor_perf_get_fw_reported_size(struct panthor_device *ptdev)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	size_t fw_size = GLB_PERFCNT_FW_SIZE(glb_iface->control->perfcnt_size);
	size_t hw_size = GLB_PERFCNT_HW_SIZE(glb_iface->control->perfcnt_size);
	size_t md_size = PERFCNT_FEATURES_MD_SIZE(glb_iface->control->perfcnt_features);

	return md_size + fw_size + hw_size;
}
#endif

#define PANTHOR_PERF_SET_BLOCK_DESC_DATA(__desc, __type, __blk_count, __phys_mask, __offset, \
										__clock_id) \
	({ \
		(__desc)->blocks[(__type)].offset = (__offset); \
		(__desc)->blocks[(__type)].block_count = (__blk_count);  \
		(__desc)->blocks[(__type)].phys_mask = (__phys_mask);   \
		(__desc)->blocks[(__type)].clock_id = (__clock_id);   \
		if ((__blk_count))                                    \
			set_bit((__type), (__desc)->available_blocks); \
		(__offset) + ((__desc)->block_size) * (__blk_count); \
	 })

static size_t get_reserved_shader_core_blocks(struct panthor_device *ptdev)
{
	u64 sc_mask = ptdev->gpu_info.shader_present;

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER))
		return fls64(sc_mask);
	else
		return ptdev->perf_info.shader_blocks;
}

#define BLK_MASK(x) ((x) ? GENMASK_ULL((x)-1, 0) : 0ULL)

static u64 get_shader_core_mask(struct panthor_device *ptdev)
{
	u64 sc_mask = ptdev->gpu_info.shader_present;

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER))
		return sc_mask;
	else
		return BLK_MASK(ptdev->perf_info.shader_blocks);
}

static u64 phys_mask_to_virt_mask(u64 main_mask, u64 subset_mask)
{
	const unsigned long parent_mask[] = {
		BITMAP_FROM_U64(main_mask),
	};
	u64 cur_bit;
	u64 virt_mask = 0;

	for_each_set_bit(cur_bit, parent_mask, BITS_PER_TYPE(u64)) {
		if (subset_mask & BIT_MASK(cur_bit)) {
			const u64 lower_mask = GENMASK_ULL(cur_bit, 0);
			const u64 vid = hweight64(main_mask & lower_mask) - 1;

			virt_mask |= BIT_MASK(vid);
		}
	}
	return virt_mask;
}

static u64 get_nx_compressed_mask(struct panthor_device *ptdev)
{
	const u64 sc_mask = ptdev->gpu_info.shader_present;
	const u64 nx_mask = ptdev->gpu_info.neural_present;

	return phys_mask_to_virt_mask(sc_mask, nx_mask);
}

static int panthor_perf_setup_fw_buffer_desc(struct panthor_device *ptdev,
		struct panthor_perf_sampler *sampler)
{
	const struct drm_panthor_perf_info *const info = &ptdev->perf_info;
	const size_t block_size = info->counters_per_block * PANTHOR_HW_COUNTER_SIZE;
	struct panthor_perf_buffer_descriptor *desc = &sampler->desc;
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	const size_t fw_sample_size = panthor_perf_get_fw_reported_size(ptdev);
#endif
	size_t offset = 0;

	trace_panthor_device_generic_work_guard(ptdev, "perf", "setup_fw_buffer_desc");

	desc->block_size = block_size;

	for (enum drm_panthor_perf_block_type type = 0; type < DRM_PANTHOR_PERF_BLOCK_MAX; type++) {
		switch (type) {
		case DRM_PANTHOR_PERF_BLOCK_METADATA:
			if (info->flags & DRM_PANTHOR_PERF_BLOCK_STATES_SUPPORT)
				offset = PANTHOR_PERF_SET_BLOCK_DESC_DATA(desc, type, 1,
						BLK_MASK(1), offset,
						DRM_PANTHOR_PERF_CLOCK_TOPLEVEL);
			break;
		case DRM_PANTHOR_PERF_BLOCK_FW:
			offset = PANTHOR_PERF_SET_BLOCK_DESC_DATA(desc, type, info->fw_blocks,
					BLK_MASK(info->fw_blocks), offset,
					DRM_PANTHOR_PERF_CLOCK_TOPLEVEL);
			break;
		case DRM_PANTHOR_PERF_BLOCK_CSHW:
			offset = PANTHOR_PERF_SET_BLOCK_DESC_DATA(desc, type, info->cshw_blocks,
					BLK_MASK(info->cshw_blocks), offset,
					DRM_PANTHOR_PERF_CLOCK_TOPLEVEL);
			break;
		case DRM_PANTHOR_PERF_BLOCK_TILER:
			offset = PANTHOR_PERF_SET_BLOCK_DESC_DATA(desc, type, info->tiler_blocks,
					BLK_MASK(info->tiler_blocks), offset,
					DRM_PANTHOR_PERF_CLOCK_TOPLEVEL);
			break;
		case DRM_PANTHOR_PERF_BLOCK_MEMSYS:
			offset = PANTHOR_PERF_SET_BLOCK_DESC_DATA(desc, type, info->memsys_blocks,
					BLK_MASK(info->memsys_blocks), offset,
					DRM_PANTHOR_PERF_CLOCK_TOPLEVEL);
			break;
		case DRM_PANTHOR_PERF_BLOCK_SHADER:
			{
				enum drm_panthor_perf_clock clock_id;
				const struct drm_panthor_perf_info *perf_info = &ptdev->perf_info;

				if (perf_info->supported_clocks &
					BIT(DRM_PANTHOR_PERF_CLOCK_SHADER))
					clock_id = DRM_PANTHOR_PERF_CLOCK_SHADER;
				else if (perf_info->supported_clocks &
					BIT(DRM_PANTHOR_PERF_CLOCK_COREGROUP))
					clock_id = DRM_PANTHOR_PERF_CLOCK_COREGROUP;
				else
					clock_id = DRM_PANTHOR_PERF_CLOCK_TOPLEVEL;

				offset = PANTHOR_PERF_SET_BLOCK_DESC_DATA(desc, type,
						get_reserved_shader_core_blocks(ptdev),
						get_shader_core_mask(ptdev),
						offset, clock_id);
				break;
			}
		case DRM_PANTHOR_PERF_BLOCK_NEURAL:
			/**
			 * We use the shader core count for both the shader cores and the neural
			 * Accelerators, since the performance counter output buffer structure
			 * dictates that the space reserved for Neural Accelerator blocks should be
			 * 1:1 with the amount of space reserved for shader cores, with empty
			 * counter blocks being zeroed.
			 */
			if (ptdev->gpu_info.gpu_features & GPU_FEATURES_NX) {
				enum drm_panthor_perf_clock clock_id;
				const struct drm_panthor_perf_info *perf_info = &ptdev->perf_info;

				if (perf_info->supported_clocks &
					BIT(DRM_PANTHOR_PERF_CLOCK_NEURAL))
					clock_id = DRM_PANTHOR_PERF_CLOCK_NEURAL;
				else if (perf_info->supported_clocks &
					BIT(DRM_PANTHOR_PERF_CLOCK_COREGROUP))
					clock_id = DRM_PANTHOR_PERF_CLOCK_COREGROUP;
				else
					clock_id = DRM_PANTHOR_PERF_CLOCK_TOPLEVEL;

				offset = PANTHOR_PERF_SET_BLOCK_DESC_DATA(desc, type,
						get_reserved_shader_core_blocks(ptdev),
						get_nx_compressed_mask(ptdev), offset, clock_id);
			}
			break;
		case DRM_PANTHOR_PERF_BLOCK_MAX:
			drm_WARN_ON_ONCE(&ptdev->base,
					"DRM_PANTHOR_PERF_BLOCK_MAX should be unreachable!");
			break;
		}
	}

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	/* Computed size is not the same as the reported size, so we should not proceed in
	 * initializing the sampling session.
	 */
	if (offset != fw_sample_size) {
		drm_err(&ptdev->base, "Computed offset %zu does not match FW offset %zu",
				offset, fw_sample_size);
		return -EINVAL;
	}
#endif

	desc->buffer_size = offset;

	return 0;
}

#define DEFINE_SESSION_STATE_CHECK(name, _state)			     \
	static bool session_is_## name(struct panthor_perf_session *session) \
	{								     \
		lockdep_assert_held(&session->state_lock);		     \
									     \
		return session->state == _state;			     \
	}

DEFINE_SESSION_STATE_CHECK(active, PANTHOR_PERF_SESSION_ACTIVE);
DEFINE_SESSION_STATE_CHECK(starting, PANTHOR_PERF_SESSION_STARTING);
DEFINE_SESSION_STATE_CHECK(stopping, PANTHOR_PERF_SESSION_STOPPING);

static bool session_is_periodic(struct panthor_perf_session *session)
{
	return !!session->sample_freq_ns;
}

static bool session_is_overflow(struct panthor_perf_session *session)
{
	lockdep_assert_held(&session->state_lock);

	return session->overflow;
}

static void session_set_state(struct panthor_perf_session *session,
			      enum panthor_perf_session_state state)
{
	lockdep_assert_held(&session->state_lock);

	session->state = state;
}

static void panthor_perf_sampler_reprogram_timer(struct panthor_perf_sampler *sampler,
						 u64 interval_ns)
{
	WRITE_ONCE(sampler->periodic_sampling.interval_ns, interval_ns);
	if (hrtimer_try_to_cancel(&sampler->periodic_sampling.timer) >= 0)
		hrtimer_start(&sampler->periodic_sampling.timer,
			ns_to_ktime(sampler->periodic_sampling.interval_ns),
				HRTIMER_MODE_REL);
}

static u64 panthor_perf_sampler_get_common_interval(struct panthor_perf_sampler *sampler)
{
	/*
	 * The sampling period is started at and reset to half a second to avoid counter overflow
	 * on a fast MCU.
	 */
	u64 common_sampling_period_ns = PANTHOR_PERF_WATCHDOG_INTERVAL_NS;
	struct list_head *pos;

	list_for_each(pos, &sampler->session_list) {
		struct panthor_perf_session *session = list_entry(pos,
				struct panthor_perf_session, sessions);

		guard(spinlock_irqsave)(&session->state_lock);

		if (session_is_active(session) && session_is_periodic(session))
			common_sampling_period_ns = MIN(common_sampling_period_ns,
							session->sample_freq_ns);
	}

	return common_sampling_period_ns;
}

static void panthor_perf_sampler_recompute_timer(struct panthor_perf_sampler *sampler)
{
	u64 common_interval_ns;
	u64 curr_time_ns;
	struct list_head *pos;

	scoped_guard(mutex, &sampler->sampler_lock) {
		curr_time_ns = ktime_get_raw_ns();
		common_interval_ns = panthor_perf_sampler_get_common_interval(sampler);

		list_for_each(pos, &sampler->session_list) {
			struct panthor_perf_session *session = list_entry(pos,
					struct panthor_perf_session, sessions);

			if (!session_is_periodic(session))
				continue;

			const u64 comp_interval_ns = rounddown(session->sample_freq_ns,
					common_interval_ns);

			session->computed_interval_ns = comp_interval_ns;
			session->last_sample_time = curr_time_ns;
		}
	}
	panthor_perf_sampler_reprogram_timer(sampler, common_interval_ns);
}

static void panthor_perf_sampler_cancel_timer(struct panthor_perf_sampler *sampler)
{
	hrtimer_cancel(&sampler->periodic_sampling.timer);
}

#define PERFCNT_IRQ_MASK (GLB_PERFCNT_SAMPLE | GLB_PERFCNT_THRESHOLD | GLB_PERFCNT_OVERFLOW)

static int panthor_perf_fw_stop_sampling(struct panthor_perf_sampler *sampler)
{
	struct panthor_device *ptdev = sampler->ptdev;
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	u32 acked;
	int ret;

	guard(mutex)(&sampler->config_lock);

	trace_panthor_device_generic_work_guard(ptdev, "perf", "fw_stop_sampling");

	panthor_perf_sampler_cancel_timer(sampler);

	if (~READ_ONCE(glb_iface->input->req) & GLB_PERFCNT_ENABLE)
		return 0;

	glb_iface->input->ack_irq_mask &= ~PERFCNT_IRQ_MASK;

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface, req, 0, GLB_PERFCNT_ENABLE);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	ret = panthor_fw_glb_wait_acks(ptdev, GLB_PERFCNT_ENABLE, &acked, FW_REQ_TIMEOUT_MS);
	if (ret)
		drm_warn(&ptdev->base, "Could not disable performance counters");

	return ret;
}

static void panthor_perf_fw_write_config(struct panthor_perf_sampler *sampler,
					 struct panthor_perf_enable_masks *em)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(sampler->ptdev);
	const struct drm_panthor_perf_info *info = &sampler->ptdev->perf_info;
	const u32 counters = info->counters_per_block;
	const u32 hdr_bits = PANTHOR_HEADER_COUNTERS /
			    (info->counters_per_block / BITS_PER_TYPE(u32));
	u32 perfcnt_config;

	lockdep_assert_held(&sampler->config_lock);

	trace_panthor_device_generic_work_guard(sampler->ptdev, "perf", "fw_write_em");

	glb_iface->input->perfcnt_csf_enable =
		compress_enable_mask(counters, em->mask[DRM_PANTHOR_PERF_BLOCK_CSHW]) | hdr_bits;
	glb_iface->input->perfcnt_shader_enable =
		compress_enable_mask(counters, em->mask[DRM_PANTHOR_PERF_BLOCK_SHADER]) | hdr_bits;
	glb_iface->input->perfcnt_mmu_l2_enable =
		compress_enable_mask(counters, em->mask[DRM_PANTHOR_PERF_BLOCK_MEMSYS]) | hdr_bits;
	glb_iface->input->perfcnt_tiler_enable =
		compress_enable_mask(counters, em->mask[DRM_PANTHOR_PERF_BLOCK_TILER]) | hdr_bits;
	glb_iface->input->perfcnt_fw_enable =
		compress_enable_mask(counters, em->mask[DRM_PANTHOR_PERF_BLOCK_FW]);
	if (glb_iface->input->perfcnt_fw_enable)
		glb_iface->input->perfcnt_fw_enable |= hdr_bits;

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	/* Explicitly always disable CSG counters. */
	glb_iface->input->perfcnt_csg_enable = 0;
#endif

	glb_iface->input->perfcnt_neural_enable =
		compress_enable_mask(counters, em->mask[DRM_PANTHOR_PERF_BLOCK_NEURAL]);
	if (sampler->ptdev->gpu_info.gpu_features & GPU_FEATURES_NX)
		glb_iface->input->perfcnt_neural_enable |= hdr_bits;

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	WRITE_ONCE(glb_iface->input->perfcnt_as, panthor_vm_jasid(panthor_fw_vm(sampler->ptdev)));
#endif
	WRITE_ONCE(glb_iface->input->perfcnt_base, panthor_kernel_bo_gpuva(sampler->rb));

	perfcnt_config = GLB_PERFCNT_CONFIG_SIZE(perf_ringbuf_slots);
	perfcnt_config |= GLB_PERFCNT_CONFIG_SET(sampler->set_config);
	if (sampler->ptdev->perf_info.flags & DRM_PANTHOR_PERF_BLOCK_STATES_SUPPORT)
		perfcnt_config |= GLB_PERFCNT_METADATA_ENABLE;
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	perfcnt_config |= GLB_PERFCNT_CONFIG_SAMPLE_SIZE(sampler->desc.buffer_size);
#endif

	WRITE_ONCE(glb_iface->input->perfcnt_config, perfcnt_config);
}

static int panthor_perf_fw_start_sampling(struct panthor_perf_sampler *sampler)
{
	struct panthor_device *ptdev = sampler->ptdev;
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	u32 acked;
	int ret;

	guard(mutex)(&sampler->config_lock);

	trace_panthor_device_generic_work_guard(ptdev, "perf", "fw_start_sampling");

	if (READ_ONCE(glb_iface->input->req) & GLB_PERFCNT_ENABLE)
		return 0;

	panthor_perf_fw_write_config(sampler, sampler->em);

	/**
	 * The spec mandates that the host zero the PRFCNT_EXTRACT register before an enable
	 * operation, and each (re-)enable will require an enable-disable pair to program
	 * the new changes onto the FW interface.
	 */
	WRITE_ONCE(glb_iface->input->perfcnt_extract, 0);

	glb_iface->input->ack_irq_mask |= PERFCNT_IRQ_MASK;

	panthor_fw_update_reqs(ptdev->fw_glb_iface_lock, glb_iface,
			req, GLB_PERFCNT_ENABLE, GLB_PERFCNT_ENABLE);
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	ret = panthor_fw_glb_wait_acks(ptdev, GLB_PERFCNT_ENABLE, &acked, FW_REQ_TIMEOUT_MS);
	if (ret)
		drm_warn(&ptdev->base, "Could not enable performance counters");

	return ret;
}

static s64 panthor_clk_get_cycles_elapsed(ktime_t start, ktime_t end, u64 rate)
{
	const ktime_t ts_diff = ktime_sub(end, start);
	struct timespec64 ts = ktime_to_timespec64(ts_diff);

	return rate * ts.tv_sec + mul_u64_u64_div_u64(ts.tv_nsec, rate, NSEC_PER_SEC);
}

static u64 panthor_clk_diff_cycles_elapsed(struct clk_diff *const rate, ktime_t curr_ts)
{
	return rate->cycles_elapsed + panthor_clk_get_cycles_elapsed(rate->ts, curr_ts,
								     rate->curr_freq);
}

static u64 panthor_perf_clk_get_cycles(struct perf_clk_data *clkd, ktime_t ts)
{
	guard(spinlock_irqsave)(&clkd->lock);

	const u64 diff_start = clkd->diff_start;
	const u64 diff_end = clkd->diff_end;

	/* Case 1: The buffer did not contain enough history to accurately estimate
	 *         the number of clock cycles. In this case, estimate based on
	 *         the last known clock frequency.
	 */
	if (ts < clkd->clk_diffs[diff_start].ts) {
		struct clk_diff *diff = &clkd->clk_diffs[diff_start];

		return diff->cycles_elapsed +
			panthor_clk_get_cycles_elapsed(diff->ts, ts, diff->prev_freq);
	}

	/* Case 2: The sample is being taken sometime after the last clock change. In this
	 *         case, this is straight-forward, and we can estimate the clock cycles based
	 *         solely off the current frequency.
	 */
	if (clkd->clk_diffs[diff_end].ts < ts)
		return panthor_clk_diff_cycles_elapsed(&clkd->clk_diffs[diff_end], ts);

	/* Case 3: The sample is being taken sometime during the window of recorded history.
	 *         Use the estimation from one of the samples.
	 */
	for (u64 i = diff_start; i != diff_end; i = (i + 1) % MAX_CLK_DIFFS) {
		if (clkd->clk_diffs[i].ts <= ts && ts < clkd->clk_diffs[(i + 1) % MAX_CLK_DIFFS].ts)
			return panthor_clk_diff_cycles_elapsed(&clkd->clk_diffs[i], ts);
	}

	return 0;
}

static void session_write_clock_samples(struct panthor_perf_sampler *sampler,
					struct panthor_perf_session *session,
					struct drm_panthor_perf_sample_header *hdr)
{
	u64 *const cycle_entry[] = {
		[DRM_PANTHOR_PERF_CLOCK_TOPLEVEL] = &hdr->toplevel_clock_cycles,
		[DRM_PANTHOR_PERF_CLOCK_COREGROUP] = &hdr->coregroup_clock_cycles,
		[DRM_PANTHOR_PERF_CLOCK_SHADER] = &hdr->shader_clock_cycles,
		[DRM_PANTHOR_PERF_CLOCK_NEURAL] = &hdr->neural_clock_cycles
	};

	for (size_t i = 0; i < PANTHOR_CLOCKS_DOMAIN_MAX; i++) {
		if (test_bit(i, sampler->clks.enabled_clks)) {
			struct perf_clk_data *clkd = &sampler->clks.clk[i];
			const ktime_t ts = hdr->timestamp_end_ns;

			*cycle_entry[i] = abs_diff(panthor_perf_clk_get_cycles(clkd, ts),
						   session->sample_start_cycles[i]);
		} else {
			*cycle_entry[i] = 0;
		}
	}
}

static void session_populate_sample_header(struct panthor_perf_sampler *sampler,
					   struct panthor_perf_session *session,
					   struct drm_panthor_perf_sample_header *hdr,
					   u8 set, u32 flags)
{
	*hdr = (struct drm_panthor_perf_sample_header) {
		.block_set = set,
		.user_data = session->user_data,
		.flags = flags,
		.timestamp_start_ns = session->sample_start_ns,
		.timestamp_end_ns = sampler->last_fw_sample_time,
	};

	session_write_clock_samples(sampler, session, hdr);
}

static void session_update_sample_header(struct panthor_perf_sampler *sampler,
					 struct panthor_perf_session *session,
					 struct drm_panthor_perf_sample_header *hdr)
{
	hdr->timestamp_end_ns = sampler->last_fw_sample_time;
	hdr->user_data = session->user_data;

	session_write_clock_samples(sampler, session, hdr);
}

typedef void (*block_callback)(struct panthor_perf_session *session,
			       struct panthor_perf_counter_block *src,
			       struct panthor_perf_counter_block *dst,
			       size_t counters_per_block);

static void session_call_per_block(const struct drm_panthor_perf_info *info,
				   struct panthor_perf_session *session,
				   block_callback cb, u8 *src, u8 *dst)
{
	const size_t block_size = get_annotated_block_size(info->counters_per_block);
	const size_t data_size =
		info->sample_size - sizeof(struct drm_panthor_perf_sample_header);

	for (size_t off = 0; off < data_size; off += block_size) {
		struct panthor_perf_counter_block *src_blk = (typeof(src_blk))(src + off);
		struct panthor_perf_counter_block *dst_blk = (typeof(dst_blk))(dst + off);

		cb(session, src_blk, dst_blk, info->counters_per_block);
	}
}

static void accumulate_block(struct panthor_perf_session *session,
			     struct panthor_perf_counter_block *src,
			     struct panthor_perf_counter_block *dst,
			     size_t counters_per_block)
{
	DECLARE_BITMAP(mask, PANTHOR_PERF_EM_BITS);

	bitmap_from_arr64(mask, dst->header.enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_clear(mask, 0, PANTHOR_HEADER_COUNTERS);

	dst->counters[PANTHOR_CTR_TIMESTAMP_HI] =
		src->counters[PANTHOR_CTR_TIMESTAMP_HI];
	dst->counters[PANTHOR_CTR_TIMESTAMP_LO] =
		src->counters[PANTHOR_CTR_TIMESTAMP_LO];

	for (size_t ctr_idx = PANTHOR_HEADER_COUNTERS; ctr_idx < counters_per_block; ctr_idx++)
		if (test_bit(ctr_idx, mask))
			dst->counters[ctr_idx] += src->counters[ctr_idx];
}

/**
 * session_accumulate_sample - Accumulate the counters that are requested by the session
 *                             into the target buffer.
 *
 * @ptdev: Panthor device
 * @sampler: Perf sampler
 * @session: Perf session
 * @session_sample: Starting offset of the sample in the userspace mapping.
 * @sampler_sample: Starting offset of the sample in the sampler intermediate buffer.
 *
 * The hardware supports counter selection at the granularity of 1 bit per 4 counters, and there
 * is a single global FW frontend to program the counter requests from multiple sessions. This may
 * lead to a large disparity between the requested and provided counters for an individual client.
 * To remove this cross-talk, we patch out the counters that have not been requested by this
 * session and update the PRFCNT_EN, the header counter containing a bitmask of enabled counters,
 * accordingly.
 */
static void session_accumulate_sample(struct panthor_device *ptdev,
				      struct panthor_perf_sampler *sampler,
				      struct panthor_perf_session *session, u8 *session_sample,
				      u8 *sampler_sample)
{
	const struct drm_panthor_perf_info *const perf_info = &ptdev->perf_info;
	const size_t sample_header_size = sizeof(struct drm_panthor_perf_sample_header);

	session_update_sample_header(sampler, session,
				     (struct drm_panthor_perf_sample_header *)session_sample);

	session_sample += sample_header_size;
	sampler_sample += sample_header_size;

	session_call_per_block(perf_info, session, accumulate_block, sampler_sample,
			       session_sample);
}

static void panthor_perf_fw_request_sample(struct panthor_perf_sampler *sampler)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(sampler->ptdev);
	bool sample;

	scoped_guard(spinlock_irqsave, &sampler->pend_lock) {
		sample = !(sampler->fw_sample_requested || atomic_read(&sampler->suspended));

		if (sample)
			sampler->fw_sample_requested = true;
	}

	if (sample) {
		panthor_fw_toggle_reqs(sampler->ptdev->fw_glb_iface_lock, glb_iface,
				req, ack, GLB_PERFCNT_SAMPLE);
		gpu_write(sampler->ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
	}
	queue_work(sampler->sample_workq, &sampler->sample_work);
}

static void populate_sample(struct panthor_perf_session *session,
			    struct panthor_perf_counter_block *src,
			    struct panthor_perf_counter_block *dst,
			    size_t counters)
{
	DECLARE_BITMAP(em_diff, PANTHOR_PERF_EM_BITS);
	const enum drm_panthor_perf_block_type type = src->header.block_type;
	unsigned long *blk_em = session->enabled_counters->mask[type];

	bitmap_from_arr64(em_diff, dst->header.enable_mask, PANTHOR_PERF_EM_BITS);
	bitmap_clear(em_diff, 0, PANTHOR_HEADER_COUNTERS);
	bitmap_andnot(em_diff, em_diff, blk_em, PANTHOR_PERF_EM_BITS);

	dst->counters[PANTHOR_CTR_PRFCNT_EN] = compress_enable_mask(counters, blk_em);

	for (size_t ctr_idx = PANTHOR_HEADER_COUNTERS; ctr_idx < counters; ctr_idx++) {
		if (test_bit(ctr_idx, em_diff))
			dst->counters[ctr_idx] = 0;
	}

	bitmap_to_arr64(dst->header.enable_mask, blk_em, PANTHOR_PERF_EM_BITS);
}

/**
 * session_populate_sample - Write out a new sample into a previously populated slot in the user
 *                           ringbuffer and update both the header of the block and the PRFCNT_EN
 *                           counter to contain only the selected subset of counters for that block.
 *
 * @ptdev: Panthor device
 * @sampler: Perf sampler
 * @session: Perf session
 * @session_sample: Pointer aligned to the start of the data section of the sample in the targeted
 *                  slot.
 * @sampler_sample: Pointer aligned to the start of the data section of the intermediate sampler
 *                  buffer.
 *
 * When a new sample slot is targeted, it must be cleared of the data already existing there,
 * enabling a direct copy from the intermediate buffer and then zeroing out any counters
 * that are not required for the current session.
 */
static void session_populate_sample(struct panthor_device *ptdev,
				    struct panthor_perf_sampler *sampler,
				    struct panthor_perf_session *session, u8 *session_sample,
				    u8 *sampler_sample)
{
	const struct drm_panthor_perf_info *const perf_info = &ptdev->perf_info;
	const size_t sample_header_size = sizeof(struct drm_panthor_perf_sample_header);

	memcpy(session_sample, sampler_sample, perf_info->sample_size);
	session_populate_sample_header(sampler, session,
				       (struct drm_panthor_perf_sample_header *)session_sample,
				       ptdev->perf->sampler.set_config, 0);

	sampler_sample += sample_header_size;
	session_sample += sample_header_size;

	session_call_per_block(perf_info, session, populate_sample, sampler_sample,
			       session_sample);
}

static bool session_has_space(struct panthor_perf_session *session, u32 needed)
{
	const u64 insert = session_read_insert_idx(session);
	const u64 extract = session_read_extract_idx(session);
	const u64 gap = insert - extract;

	/* Special case: the CIRC_* macros assume that head == tail can either mean empty or full.
	 * Since both the head and tail are u64s in this case, the overflow cases can be ignored,
	 * meaning head == tail -> the ring buffer is empty.
	 */
	if (!gap)
		return true;

	if (gap >= session->ringbuf_slots)
		return false;

	return (CIRC_SPACE(insert, extract, session->ringbuf_slots) + 1) >= needed;
}

static void session_copy_sample(struct panthor_device *ptdev,
		struct panthor_perf_session *session)
{
	struct panthor_perf *perf = ptdev->perf;
	struct panthor_perf_sampler *sampler = &perf->sampler;
	const size_t sample_size = ptdev->perf_info.sample_size;
	const u32 slots = session->ringbuf_slots;
	u8 *new_sample;

	trace_panthor_device_generic_work_guard(ptdev, "perf", "session_copy_sample");

	scoped_guard(spinlock_irqsave, &session->state_lock) {
		if (session_is_starting(session) ||
			(!session_is_active(session) && !session_is_stopping(session))
			|| session_is_overflow(session))
			return;
	}

	const u64 insert_idx = session_read_insert_idx(session);

	new_sample = session->samples + (insert_idx % slots) * sample_size;

	if (session->accum_idx != insert_idx) {
		session_populate_sample(ptdev, sampler, session, new_sample, perf->sampler.sample);
		session->accum_idx = insert_idx;
	} else
		session_accumulate_sample(ptdev, sampler, session, new_sample,
					  perf->sampler.sample);
}

static int session_mark_overflow(struct panthor_device *ptdev,
		struct panthor_perf_session *session)
{
	struct panthor_perf *perf = ptdev->perf;
	struct panthor_perf_sampler *sampler = &perf->sampler;
	const size_t sample_size = ptdev->perf_info.sample_size;
	const u32 slots = session->ringbuf_slots;
	u8 *new_sample;

	trace_panthor_device_generic_work_guard(ptdev, "perf", "session_mark_overflow");

	if (!session_has_space(session, 1))
		return -ENOSPC;

	const u64 insert_idx = session_read_insert_idx(session);

	new_sample = session->samples + (insert_idx % slots) * sample_size;

	session_populate_sample_header(sampler, session,
			(struct drm_panthor_perf_sample_header *)new_sample,
			ptdev->perf->sampler.set_config, DRM_PANTHOR_PERF_SAMPLE_OVERFLOW);

	scoped_guard(spinlock_irqsave, &session->state_lock)
		session->overflow = true;

	return 0;
}

static bool session_should_emit_periodic(struct panthor_perf_session *const session)
{
	const u64 current_time_ns = ktime_get_raw_ns();
	const bool past_deadline = (current_time_ns - session->sample_start_ns) >
		session->computed_interval_ns;
	const bool has_extra_space = session_has_space(session, 2);

	return past_deadline && has_extra_space;
}

static void session_publish_sample(struct panthor_perf_session *session)
{
	const u64 insert_idx = session_read_insert_idx(session);

	session_write_insert_idx(session, insert_idx + 1);

	/* Since we are about to notify userspace, we must ensure that all changes to memory
	 * are visible.
	 */
	wmb();

	eventfd_signal(session->eventfd);
}

static void session_write_start_cycles(struct panthor_perf_sampler *sampler,
					struct panthor_perf_session *session)
{
	for (size_t i = 0; i < PANTHOR_CLOCKS_DOMAIN_MAX; i++) {
		if (test_bit(i, sampler->clks.enabled_clks)) {
			struct perf_clk_data *clkd = &sampler->clks.clk[i];
			const ktime_t start_ns = session->sample_start_ns;

			session->sample_start_cycles[i] = panthor_perf_clk_get_cycles(clkd,
										      start_ns);
		} else {
			session->sample_start_cycles[i] = 0;
		}
	}
}

static void session_patch_headers(struct panthor_perf_sampler *sampler,
				  struct panthor_perf_session *session)
{
	const struct drm_panthor_perf_info *const info = &sampler->ptdev->perf_info;
	const size_t sample_size = info->sample_size;
	const u64 insert_idx = session_read_insert_idx(session);
	const u32 slots = session->ringbuf_slots;
	u8 *sample = session->samples + (insert_idx % slots) * sample_size;
	struct drm_panthor_perf_sample_header *hdr = (typeof(hdr))sample;

	session_update_sample_header(sampler, session, hdr);
}

static void session_emit_sample(struct panthor_perf_sampler *sampler,
				struct panthor_perf_session *session)
{
	guard(spinlock_irqsave)(&session->state_lock);

	if (session_is_starting(session)) {
		session_set_state(session, PANTHOR_PERF_SESSION_ACTIVE);
		goto update_session;
	}

	if (session_is_stopping(session)) {
		/* For periodic sessions, the last on-going sample may get converted to a stop
		 * sample. This requires patching the header to update the user-data.
		 */
		if (session->accum_idx != session_read_insert_idx(session))
			session_patch_headers(sampler, session);

		session_publish_sample(session);
		goto handle_stopping;
	}

	if (!session_is_active(session))
		return;

	if (!session_is_periodic(session) && session->sample_pending) {
		session_publish_sample(session);
		session->sample_pending = false;
		goto update_session;
	}

	if (session_is_periodic(session) && session_should_emit_periodic(session)) {
		session_publish_sample(session);
		goto update_session;
	}

	return;

handle_stopping:
	if (session_is_stopping(session))
		session_set_state(session, PANTHOR_PERF_SESSION_STOPPED);

update_session:
	session->sample_start_ns = sampler->last_fw_sample_time;
	session_write_start_cycles(sampler, session);
	wake_up_all(&session->state_wq);
}

static bool session_is_started(struct panthor_perf_session *session)
{
	guard(spinlock_irqsave)(&session->state_lock);

	return session->state == PANTHOR_PERF_SESSION_ACTIVE;
}

static bool session_is_stopped(struct panthor_perf_session *session)
{
	guard(spinlock_irqsave)(&session->state_lock);

	return session->state == PANTHOR_PERF_SESSION_STOPPED;
}

static void sampler_emit_samples(struct panthor_device *ptdev,
				 struct panthor_perf_sampler *sampler)
{
	struct list_head *pos, *tmp;

	guard(mutex)(&sampler->sampler_lock);

	list_for_each_safe(pos, tmp, &sampler->session_list) {
		struct panthor_perf_session *session = list_entry(pos,
				struct panthor_perf_session, sessions);

		session_emit_sample(sampler, session);
	}
}

static void sampler_copy_samples(struct panthor_device *ptdev, struct panthor_perf_sampler *sampler)
{
	struct list_head *pos;

	guard(mutex)(&sampler->sampler_lock);

	list_for_each(pos, &sampler->session_list) {
		struct panthor_perf_session *session = list_entry(pos,
				struct panthor_perf_session, sessions);

		session_copy_sample(ptdev, session);
	}
}

static void sampler_handle_fw_samples(struct panthor_device *ptdev,
				      struct panthor_perf_sampler *sampler)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	const u32 extract_idx = READ_ONCE(glb_iface->input->perfcnt_extract);
	const u32 insert_idx = READ_ONCE(glb_iface->output->perfcnt_insert);

	/* If the sample was requested around a reset, some time may be needed
	 * for the FW interface to be updated, so we reschedule sample processing
	 * and return immediately.
	 */
	if (panthor_device_reset_is_pending(ptdev)) {
		queue_work(sampler->sample_workq, &sampler->sample_work);
		return;
	}

	panthor_perf_handle_fw_samples(ptdev, extract_idx, insert_idx);
	WRITE_ONCE(glb_iface->input->perfcnt_extract, insert_idx);

	sampler_copy_samples(ptdev, sampler);
	sampler_emit_samples(ptdev, sampler);

	memset(sampler->sample, 0, ptdev->perf_info.sample_size);
}

static void sampler_handle_fake_samples(struct panthor_device *ptdev,
				       struct panthor_perf_sampler *sampler)
{
	panthor_perf_handle_fake_samples(ptdev);
	sampler_copy_samples(ptdev, sampler);
	sampler_emit_samples(ptdev, sampler);

	memset(sampler->sample, 0, ptdev->perf_info.sample_size);
}

static void sampler_handle_fw_overflow(struct panthor_device *ptdev,
				       struct panthor_perf_sampler *sampler)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	const u32 insert_idx = READ_ONCE(glb_iface->output->perfcnt_insert);

	WRITE_ONCE(glb_iface->input->perfcnt_extract, insert_idx);

	scoped_guard(mutex, &sampler->sampler_lock)
	{
		struct list_head *pos;

		list_for_each(pos, &sampler->session_list) {
			struct panthor_perf_session *session = list_entry(pos,
					struct panthor_perf_session, sessions);

			session_mark_overflow(ptdev, session);
		}
	}

	sampler_emit_samples(ptdev, sampler);
}

static bool panthor_perf_fw_has_sample(struct panthor_device *ptdev)
{
	struct panthor_fw_global_iface *const glb_iface = panthor_fw_get_glb_iface(ptdev);
	const u32 extract_idx = READ_ONCE(glb_iface->input->perfcnt_extract);
	const u32 insert_idx = READ_ONCE(glb_iface->output->perfcnt_insert);
	const u32 ack = READ_ONCE(glb_iface->output->ack);
	const u32 req = READ_ONCE(glb_iface->input->req);
	const bool sample = ((req & GLB_PERFCNT_SAMPLE) == (ack & GLB_PERFCNT_SAMPLE));

	return sample && (insert_idx != extract_idx);
}

static bool panthor_perf_fw_has_overflow(struct panthor_device *ptdev)
{
	struct panthor_fw_global_iface *const glb_iface = panthor_fw_get_glb_iface(ptdev);

	const u32 ack = READ_ONCE(glb_iface->output->ack);
	const u32 req = READ_ONCE(glb_iface->input->req);

	return (req ^ ack) & GLB_PERFCNT_OVERFLOW;
}

static bool panthor_perf_fw_has_threshold(struct panthor_device *ptdev)
{
	struct panthor_fw_global_iface *const glb_iface = panthor_fw_get_glb_iface(ptdev);

	const u32 ack = READ_ONCE(glb_iface->output->ack);
	const u32 req = READ_ONCE(glb_iface->input->req);

	return (req ^ ack) & GLB_PERFCNT_THRESHOLD;
}

void panthor_perf_report_irq(struct panthor_device *ptdev, u32 status)
{
	struct panthor_fw_global_iface *glb_iface;
	struct panthor_perf *const perf = ptdev->perf;
	struct panthor_perf_sampler *sampler;

	trace_panthor_device_generic_work_guard(ptdev, "perf", "report_irq");

	if (!(status & JOB_INT_GLOBAL_IF))
		return;

	if (!perf)
		return;

	sampler = &perf->sampler;
	glb_iface =  panthor_fw_get_glb_iface(ptdev);

	const u32 ack = READ_ONCE(glb_iface->output->ack);
	const u32 req = READ_ONCE(glb_iface->input->req);
	const bool overflow = (req ^ ack) & GLB_PERFCNT_OVERFLOW;
	const bool threshold = (req ^ ack) & GLB_PERFCNT_THRESHOLD;
	const bool sample_acked = ((req & GLB_PERFCNT_SAMPLE) == (ack & GLB_PERFCNT_SAMPLE));
	const u32 extract_idx = READ_ONCE(glb_iface->input->perfcnt_extract);
	const u32 insert_idx = READ_ONCE(glb_iface->output->perfcnt_insert);
	const bool has_sample = sample_acked && insert_idx != extract_idx;

	if (sample_acked) {
		guard(spinlock_irqsave)(&sampler->pend_lock);
		sampler->fw_sample_requested = false;
	}

	if (overflow || threshold || has_sample)
		queue_work(sampler->sample_workq, &sampler->sample_work);
}

static void panthor_perf_sample_worker(struct work_struct *work)
{
	struct panthor_perf_sampler *sampler = container_of(work, struct panthor_perf_sampler,
							    sample_work);
	struct panthor_device *const ptdev = sampler->ptdev;

	if (panthor_perf_fw_has_sample(ptdev) || panthor_perf_fw_has_threshold(ptdev))
		sampler_handle_fw_samples(ptdev, sampler);
	else if (panthor_perf_fw_has_overflow(ptdev))
		sampler_handle_fw_overflow(ptdev, sampler);
	else if (atomic_read(&sampler->suspended))
		sampler_handle_fake_samples(ptdev, sampler);
}

static enum hrtimer_restart periodic_sampler(struct hrtimer *timer)
{
	struct panthor_perf_sampler *sampler = container_of(timer, struct panthor_perf_sampler,
			periodic_sampling.timer);

	panthor_perf_fw_request_sample(sampler);

	hrtimer_forward_now(&sampler->periodic_sampling.timer,
			ns_to_ktime(READ_ONCE(sampler->periodic_sampling.interval_ns)));

	return HRTIMER_RESTART;
}

static void panthor_perf_clk_add_diff(struct perf_clk_data *clkd, ktime_t ts, u64 prev_freq,
				     u64 curr_freq)
{
	const u64 diff_start = clkd->diff_start;
	const u64 diff_end = clkd->diff_end;
	const u64 next_diff = (diff_end + 1) % MAX_CLK_DIFFS;
	struct clk_diff *last_change = &clkd->clk_diffs[diff_end];
	struct clk_diff *curr_change = &clkd->clk_diffs[next_diff];

	/* If there's no space, we discard the oldest sample in history. */
	if (!CIRC_SPACE(diff_end, diff_start, MAX_CLK_DIFFS))
		clkd->diff_start = (clkd->diff_start + 1) % MAX_CLK_DIFFS;

	*curr_change = (struct clk_diff) {
		.prev_freq = prev_freq,
		.curr_freq = curr_freq,
		.ts = ts,
		.cycles_elapsed = panthor_clk_diff_cycles_elapsed(last_change, ts),
	};
	clkd->diff_end = next_diff;
}

static int panthor_perf_clk_not_callback(struct notifier_block *nb, unsigned long event,
					 void *data)
{
	struct perf_clk_data *clkd = container_of(nb, struct perf_clk_data, nb);
	struct clk_notifier_data *cd = data;

	if (event == POST_RATE_CHANGE)
		return NOTIFY_DONE;

	guard(spinlock_irqsave)(&clkd->lock);

	const ktime_t change_ts = ktime_get_raw_ns();

	panthor_perf_clk_add_diff(clkd, change_ts, cd->old_rate, cd->new_rate);

	return NOTIFY_OK;
}

static int panthor_perf_clk_init(struct panthor_device *ptdev,
		struct panthor_perf_sampler *sampler)
{
	int ret;
	size_t i;
	struct {
		enum panthor_clk_domain_id id;
		struct clk *clk;
	} clk_map[] = {
		{ PANTHOR_CLOCKS_CORE_DOMAIN_ID, ptdev->clks.core.clk },
		{ PANTHOR_CLOCKS_STACKS_DOMAIN_ID, ptdev->clks.stacks.clk },
		{ PANTHOR_CLOCKS_COREGROUP_DOMAIN_ID, ptdev->clks.coregroup.clk },
		{ PANTHOR_CLOCKS_NEURAL_DOMAIN_ID, ptdev->clks.neural.clk },
	};

	const ktime_t ts = ktime_get_raw_ns();

	for (i = 0; i < ARRAY_SIZE(clk_map); i++) {
		enum panthor_clk_domain_id id = clk_map[i].id;
		struct clk *clk = clk_map[i].clk;

		if (!clk)
			continue;

		struct perf_clk_data *clkd = &sampler->clks.clk[i];
		struct notifier_block *nb = &clkd->nb;

		spin_lock_init(&clkd->lock);
		set_bit(id, sampler->clks.enabled_clks);

		clkd->clk_diffs[clkd->diff_end++] = (struct clk_diff) {
			.curr_freq = clk_get_rate(clk),
			.ts = ts,
			.cycles_elapsed = 0,
		};

		nb->notifier_call = panthor_perf_clk_not_callback;

		ret = clk_notifier_register(clk, nb);
		if (ret) {
			drm_err(&ptdev->base, "Could not register notifier on clock %d.", id);
			goto err;
		}
	}

	return 0;
err:
	while (i-- > 0) {
		enum panthor_clk_domain_id id = clk_map[i].id;
		struct clk *clk = clk_map[i].clk;

		clk_notifier_unregister(clk, &sampler->clks.clk[id].nb);
	}
	return ret;
}

static int panthor_perf_sampler_init(struct panthor_perf_sampler *sampler,
		struct panthor_device *ptdev)
{
	struct panthor_perf_enable_masks *em;
	struct panthor_kernel_bo *bo;
	struct workqueue_struct *wq;
	u8 *sample;
	int ret;

	trace_panthor_device_generic_work_guard(ptdev, "perf", "sampler_init");

	ret = panthor_perf_setup_fw_buffer_desc(ptdev, sampler);
	if (ret) {
		drm_err(&ptdev->base,
				"Failed to setup descriptor for FW ring buffer, err = %d", ret);
		return ret;
	}

	bo = panthor_kernel_bo_create(ptdev, panthor_fw_vm(ptdev),
			sampler->desc.buffer_size * perf_ringbuf_slots,
			DRM_PANTHOR_BO_NO_MMAP, 0,
			DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
			DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED,
			PANTHOR_VM_KERNEL_AUTO_VA, "perf_sampler");

	if (IS_ERR_OR_NULL(bo))
		return IS_ERR(bo) ? PTR_ERR(bo) : -ENOMEM;

	ret = panthor_kernel_bo_vmap(bo);
	if (ret)
		goto cleanup_bo;

	const size_t sample_size = ptdev->perf_info.sample_size;

	if (!sample_size) {
		ret = -EINVAL;
		goto cleanup_vmap;
	}

	em = kzalloc(sizeof(*em), GFP_KERNEL);
	if (!em) {
		ret = -ENOMEM;
		goto cleanup_vmap;
	}

	wq = alloc_workqueue("panthor_perf_wq", WQ_HIGHPRI | WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!wq) {
		ret = -EINVAL;
		goto cleanup_em;
	}

	sample = kzalloc(sample_size, GFP_KERNEL);
	if (!sample) {
		ret = -ENOMEM;
		goto cleanup_wq;
	}

	INIT_WORK(&sampler->sample_work, panthor_perf_sample_worker);
	disable_work(&sampler->sample_work);
	sampler->rb = bo;
	sampler->sample = sample;
	sampler->sample_slots = perf_ringbuf_slots;
	sampler->em = em;
	sampler->sample_workq = wq;
	sampler->periodic_sampling.interval_ns = div_u64(NSEC_PER_SEC, 2);
	hrtimer_setup(&sampler->periodic_sampling.timer, periodic_sampler, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);

	mutex_init(&sampler->sampler_lock);
	mutex_init(&sampler->config_lock);
	spin_lock_init(&sampler->pend_lock);
	INIT_LIST_HEAD(&sampler->session_list);
	atomic_set(&sampler->suspended, 0);
	atomic_set(&sampler->disabled, 1);
	sampler->last_fw_sample_time = U64_MAX;
	sampler->suspend_time_ns = 0;
	sampler->resume_time_ns = 0;

	ret = panthor_perf_clk_init(ptdev, sampler);
	if (ret)
		goto cleanup_sample;

	sampler->ptdev = ptdev;

	return 0;

cleanup_sample:
	kfree(sample);

cleanup_wq:
	destroy_workqueue(wq);

cleanup_em:
	kfree(em);

cleanup_vmap:
	panthor_kernel_bo_vunmap(bo);

cleanup_bo:
	panthor_kernel_bo_destroy(bo);

	return ret;
}

static int sampler_has_clients(struct panthor_perf_sampler *sampler)
{
	guard(mutex)(&sampler->sampler_lock);

	return !list_empty(&sampler->session_list);
}

static int sampler_enable(struct panthor_perf_sampler *sampler)
{
	int ret;

	if (!sampler_has_clients(sampler) ||
		!atomic_read(&sampler->disabled))
		return 0;

	ret = panthor_perf_fw_start_sampling(sampler);
	if (ret)
		return ret;

	enable_work(&sampler->sample_work);
	panthor_perf_sampler_recompute_timer(sampler);

	atomic_set(&sampler->disabled, 0);

	return ret;
}

static int sampler_disable(struct panthor_perf_sampler *sampler)
{
	int ret;

	if (!sampler_has_clients(sampler) ||
		atomic_read(&sampler->disabled))
		return 0;

	panthor_perf_sampler_cancel_timer(sampler);

	disable_work_sync(&sampler->sample_work);

	ret = panthor_perf_fw_stop_sampling(sampler);
	if (ret)
		return ret;

	atomic_set(&sampler->disabled, 1);

	return ret;
}

static void panthor_perf_clk_term(struct panthor_device *ptdev,
				  struct panthor_perf_sampler *sampler)
{
	struct {
		enum panthor_clk_domain_id id;
		struct clk *clk;
	} clk_map[] = {
		{ PANTHOR_CLOCKS_CORE_DOMAIN_ID, ptdev->clks.core.clk },
		{ PANTHOR_CLOCKS_STACKS_DOMAIN_ID, ptdev->clks.stacks.clk },
		{ PANTHOR_CLOCKS_COREGROUP_DOMAIN_ID, ptdev->clks.coregroup.clk },
		{ PANTHOR_CLOCKS_NEURAL_DOMAIN_ID, ptdev->clks.neural.clk },
	};

	for (size_t i = 0; i < ARRAY_SIZE(clk_map); i++) {
		enum panthor_clk_domain_id id = clk_map[i].id;
		struct clk *clk = clk_map[i].clk;

		if (!test_bit(id, sampler->clks.enabled_clks))
			continue;

		clk_notifier_unregister(clk, &sampler->clks.clk[i].nb);
	}
}

static void panthor_perf_sampler_term(struct panthor_perf_sampler *sampler)
{
	int ret;

	trace_panthor_device_generic_work_guard(sampler->ptdev, "perf", "sampler_term");

	ret = sampler_disable(sampler);
	if (ret)
		drm_err(&sampler->ptdev->base, "Failed to disable performance counter sampling!");

	panthor_perf_clk_term(sampler->ptdev, sampler);

	destroy_workqueue(sampler->sample_workq);

	panthor_kernel_bo_vunmap(sampler->rb);
	panthor_kernel_bo_destroy(sampler->rb);

	kfree(sampler->sample);
	kfree(sampler->em);
}

static void sampler_compute_enable_mask(struct panthor_perf_sampler *sampler)
{
	lockdep_assert_held(&sampler->sampler_lock);

	struct list_head *snode;
	struct panthor_perf_enable_masks em = {};

	list_for_each(snode, &sampler->session_list)
	{
		struct panthor_perf_session *session =
			container_of(snode, typeof(*session), sessions);

		panthor_perf_em_add(&em, session->enabled_counters);
	}

	*sampler->em = em;
}

static void sampler_attach_client(struct panthor_perf_sampler *sampler,
				  struct panthor_perf_session *session)
{
	session_get(session);
	scoped_guard(mutex, &sampler->sampler_lock) {
		list_add_tail(&session->sessions, &sampler->session_list);
		sampler_compute_enable_mask(sampler);
	}
}

static void sampler_detach_client(struct panthor_perf_sampler *sampler,
				  struct panthor_perf_session *session)
{
	scoped_guard(mutex, &sampler->sampler_lock) {
		list_del_init(&session->sessions);
		sampler_compute_enable_mask(sampler);
	}
	session_put(session);
}

static int panthor_perf_sampler_add(struct panthor_perf_sampler *sampler,
		struct panthor_perf_session *session,
		u8 set)
{
	int ret = 0;

	trace_panthor_device_generic_work_guard(sampler->ptdev, "perf", "sampler_add");

	scoped_guard(mutex, &sampler->sampler_lock) {
		if (list_empty(&sampler->session_list))
			sampler->set_config = set;
		else
			if (sampler->set_config != set)
				return -EBUSY;
	}

	ret = sampler_disable(sampler);
	if (ret)
		return ret;

	sampler_attach_client(sampler, session);

	ret = sampler_enable(sampler);
	if (ret)
		goto cleanup_session;

	return ret;
cleanup_session:
	sampler_detach_client(sampler, session);

	(void)sampler_enable(sampler);

	return ret;
}

static int panthor_perf_sampler_remove_session(struct panthor_perf_sampler *sampler,
					       struct panthor_perf_session *session)
{
	int en, dis;

	trace_panthor_device_generic_work_guard(sampler->ptdev, "perf", "sampler_remove_session");

	/*
	 * Even if the disable fails,  the session must be removed, so the error
	 * is ignored.
	 */
	dis = sampler_disable(sampler);

	sampler_detach_client(sampler, session);

	en = sampler_enable(sampler);

	return dis ? : en;
}

/**
 * panthor_perf_init - Initialize the performance counter subsystem.
 * @ptdev: Panthor device
 *
 * The performance counters require the FW interface to be available to setup the
 * sampling ringbuffers, so this must be called only after FW is initialized.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_init(struct panthor_device *ptdev)
{
	struct panthor_perf *perf __free(kfree) = NULL;
	int ret;

	if (!ptdev)
		return -EINVAL;

	panthor_perf_info_init(ptdev);

	perf = kzalloc(sizeof(*perf), GFP_KERNEL);
	if (!perf)
		return -ENOMEM;

	xa_init_flags(&perf->sessions, XA_FLAGS_ALLOC);

	perf->session_range = (struct xa_limit) {
		.min = 0,
		.max = 16,
	};

	ret = panthor_perf_sampler_init(&perf->sampler, ptdev);
	if (ret)
		return ret;

	drm_info(&ptdev->base, "Performance counter subsystem initialized");

	ptdev->perf = no_free_ptr(perf);

	return ret;
}

typedef bool (*session_state_cb)(struct panthor_perf_session *session);

/**
 * panthor_perf_sampler_request_initial - Request an initial sample.
 * @sampler: Panthor sampler
 * @session: Target session
 * @sample_type: The type of sample being requested.
 *
 * Perform a synchronous sample for scenarios where the sample must complete for the user to
 * unambiguously know the state of the session. The two cases where this may be used are:
 * - starting a new session (initial samples): any data from before this sample must not show up
 *   in a new sampling session.
 * - stopping an existing session: the eventfd may already have been signalled, meaning the
 *   user may not find out when the session is stopped and continue waiting for more samples.
 *
 * Return: 0 on success, -ETIMEDOUT on wait failure, and -EBUSY if the session is already waiting
 *         for a sample.
 */
static int panthor_perf_sampler_request_sync(struct panthor_perf_sampler *sampler,
					     struct panthor_perf_session *session,
					     session_state_cb cb)
{
	int ret;

	panthor_perf_fw_request_sample(sampler);

	ret = wait_event_timeout(session->state_wq, cb(session),
				 msecs_to_jiffies(FW_REQ_TIMEOUT_MS));

	return ret ? 0 : -ETIMEDOUT;
}

static int session_validate_set(u8 set)
{
	if (set > DRM_PANTHOR_PERF_SET_TERTIARY)
		return -EINVAL;

	if (set == DRM_PANTHOR_PERF_SET_PRIMARY)
		return 0;

	if (set > DRM_PANTHOR_PERF_SET_PRIMARY)
		return capable(CAP_PERFMON) ? 0 : -EACCES;

	return -EINVAL;
}

/**
 * panthor_perf_session_setup - Create a user-visible session.
 *
 * @ptdev: Handle to the panthor device.
 * @perf: Handle to the perf control structure.
 * @setup_args: Setup arguments passed in via ioctl.
 * @pfile: Panthor file associated with the request.
 *
 * Creates a new session associated with the session ID returned. When initialized, the
 * session must explicitly request sampling to start with a successive call to PERF_CONTROL.START.
 *
 * Return: non-negative session identifier on success or negative error code on failure.
 */
int panthor_perf_session_setup(struct panthor_device *ptdev, struct panthor_perf *perf,
		struct drm_panthor_perf_cmd_setup *setup_args,
		struct panthor_file *pfile)
{
	struct panthor_perf_session *session;
	struct drm_gem_object *ringbuffer;
	struct drm_gem_object *control;
	const size_t slots = setup_args->sample_slots;
	struct panthor_perf_enable_masks *em;
	struct iosys_map rb_map, ctrl_map;
	size_t user_sample_size;
	u32 session_id;
	int ret;

	if (!perf)
		return -EOPNOTSUPP;

	trace_panthor_device_generic_work_guard(ptdev, "perf", "session_setup");

	ret = session_validate_set(setup_args->block_set);
	if (ret) {
		drm_err(&ptdev->base, "Did not meet requirements for set %d\n",
				setup_args->block_set);
		return ret;
	}

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session)
		return -ENOMEM;

	ringbuffer = drm_gem_object_lookup(pfile->drm_file, setup_args->ringbuf_handle);
	if (!ringbuffer) {
		drm_err(&ptdev->base, "Could not find handle %d!\n", setup_args->ringbuf_handle);
		ret = -EINVAL;
		goto cleanup_session;
	}

	control = drm_gem_object_lookup(pfile->drm_file, setup_args->control_handle);
	if (!control) {
		drm_err(&ptdev->base, "Could not find handle %d!\n", setup_args->control_handle);
		ret = -EINVAL;
		goto cleanup_ringbuf;
	}

	if (!is_power_of_2(slots)) {
		drm_err(&ptdev->base, "Slot (%zu) is not a power of 2!", slots);
		ret = -EINVAL;
		goto cleanup_control;
	}

	if (slots < PANTHOR_PERF_RINGBUF_SLOTS_MIN || slots > PANTHOR_PERF_RINGBUF_SLOTS_MAX) {
		drm_err(&ptdev->base, "Slots (%zu) not within permitted range [%u, %u]",
			slots, PANTHOR_PERF_RINGBUF_SLOTS_MIN, PANTHOR_PERF_RINGBUF_SLOTS_MAX);
		ret = -EINVAL;
		goto cleanup_control;
	}

	user_sample_size = ptdev->perf_info.sample_size * slots;

	if (ringbuffer->size != PFN_ALIGN(user_sample_size)) {
		drm_err(&ptdev->base, "Incorrect ringbuffer size from userspace: user %zu vs kernel %lu\n",
				ringbuffer->size, PFN_ALIGN(user_sample_size));
		ret = -ENOMEM;
		goto cleanup_control;
	}

	ret = drm_gem_vmap(ringbuffer, &rb_map);
	if (ret)
		goto cleanup_control;

	ret = drm_gem_vmap(control, &ctrl_map);
	if (ret)
		goto cleanup_ring_map;

	session->eventfd = eventfd_ctx_fdget(setup_args->fd);
	if (IS_ERR(session->eventfd)) {
		drm_err(&ptdev->base, "Invalid eventfd %d!\n", setup_args->fd);
		ret = PTR_ERR_OR_ZERO(session->eventfd) ?: -EINVAL;
		goto cleanup_control_map;
	}

	em = panthor_perf_create_em(ptdev, setup_args);
	if (IS_ERR(em)) {
		ret = PTR_ERR(em);
		goto cleanup_eventfd;
	}

	if (setup_args->sample_freq_ns) {
		const u64 sample_interval_ns = setup_args->sample_freq_ns;
		const u64 clamped_interval_ns = clamp(sample_interval_ns,
						      PANTHOR_PERF_PERIODIC_MIN_SAMPLE_NS,
						      sample_interval_ns);

		setup_args->sample_freq_ns = clamped_interval_ns;
	}

	kref_init(&session->ref);
	INIT_LIST_HEAD(&session->sessions);
	init_waitqueue_head(&session->state_wq);
	spin_lock_init(&session->state_lock);
	session->enabled_counters = em;
	session->sample_freq_ns = setup_args->sample_freq_ns;
	session->ring_buf = ringbuffer;
	session->ringbuf_slots = slots;
	session->control_buf = control;
	session->pfile = pfile;
	session->accum_idx = U32_MAX;
	session->control = ctrl_map.vaddr;
	session->samples = rb_map.vaddr;

	*session->control = (struct drm_panthor_perf_ringbuf_control) { 0 };

	ret = panthor_device_resume_and_get(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Could not get rpm reference for perf, err = %d", ret);
		goto cleanup_em;
	}

	ret = panthor_perf_sampler_add(&perf->sampler, session, setup_args->block_set);
	if (ret) {
		drm_err(&ptdev->base, "Could not attach new client to sampler, err = %d", ret);
		goto cleanup_rpm;
	}

	ret = xa_alloc_cyclic(&perf->sessions, &session_id, session, perf->session_range,
			&perf->next_session, GFP_KERNEL);
	if (ret < 0) {
		drm_err(&ptdev->base, "System session limit exceeded.\n");
		ret = -EBUSY;
		goto cleanup_sampler_remove;
	}

	pm_runtime_put(ptdev->base.dev);

	return (int)session_id;

cleanup_sampler_remove:
	panthor_perf_sampler_remove_session(&perf->sampler, session);

cleanup_rpm:
	pm_runtime_put(ptdev->base.dev);

cleanup_em:
	kfree(em);

cleanup_eventfd:
	eventfd_ctx_put(session->eventfd);

cleanup_control_map:
	drm_gem_vunmap(control, &ctrl_map);

cleanup_ring_map:
	drm_gem_vunmap(ringbuffer, &rb_map);

cleanup_control:
	drm_gem_object_put(control);

cleanup_ringbuf:
	drm_gem_object_put(ringbuffer);

cleanup_session:
	kfree(session);

	return ret;
}

static int session_try_stop(struct panthor_perf_session *session, u64 user_data)
{
	guard(spinlock_irqsave)(&session->state_lock);

	if (!session_is_active(session))
		return 0;

	if (session_is_starting(session))
		return -EBUSY;

	if (!session_is_periodic(session) && session->sample_pending)
		return -EBUSY;

	/* Must have at least one slot remaining in the ringbuffer to sample. */
	if (WARN_ON_ONCE(!session_has_space(session, 1)))
		return -ENOSPC;

	/* If the previous wait for stopping timed out, allow the user to try again. */
	if (session_is_stopping(session))
		return 1;

	session_set_state(session, PANTHOR_PERF_SESSION_STOPPING);
	session->user_data = user_data;

	return 1;
}

static int session_stop(struct panthor_perf *perf, struct panthor_perf_session *session,
		u64 user_data)
{
	int ret;

	ret = session_try_stop(session, user_data);
	if (ret <= 0)
		return ret;

	ret = panthor_perf_sampler_request_sync(&perf->sampler, session, session_is_stopped);

	/* Remove the contribution of this session to the timer callback. At this point, the
	 * state will be set correctly.
	 */
	if (session_is_periodic(session))
		panthor_perf_sampler_recompute_timer(&perf->sampler);

	return ret;
}

static int session_try_start(struct panthor_perf_session *session, u64 user_data)
{
	guard(spinlock_irqsave)(&session->state_lock);

	if (session_is_active(session))
		return 0;

	if (session_is_stopping(session))
		return -EBUSY;

	if (session_is_active(session) || session_is_starting(session))
		return 0;

	session_set_state(session, PANTHOR_PERF_SESSION_STARTING);
	session->user_data = user_data;

	return 1;
}

static int session_start(struct panthor_perf *perf, struct panthor_perf_session *session,
		u64 user_data)
{
	int ret;

	ret = session_try_start(session, user_data);
	if (ret <= 0)
		return ret;

	ret = panthor_perf_sampler_request_sync(&perf->sampler, session, session_is_started);
	if (ret)
		return ret;

	if (session_is_periodic(session))
		panthor_perf_sampler_recompute_timer(&perf->sampler);

	return ret;
}

static int session_try_sample(struct panthor_perf_session *session, u64 user_data)
{
	guard(spinlock_irqsave)(&session->state_lock);

	/* Manual sampling for periodic sessions is forbidden. */
	if (session_is_periodic(session))
		return -EINVAL;

	if (!session_is_active(session))
		return -EINVAL;

	if (session_is_stopping(session) || session->sample_pending)
		return -EBUSY;

	if (session_is_overflow(session))
		return -EACCES;

	/*
	 * Must have at least two slots remaining in the ringbuffer to sample: one for
	 * the current sample, and one for a stop sample, since a stop command should
	 * always be acknowledged by taking a final sample and stopping the session.
	 */
	if (!session_has_space(session, 2))
		return -ENOSPC;

	session->sample_pending = true;
	session->user_data = user_data;

	return 1;
}

static int session_sample(struct panthor_perf *perf, struct panthor_perf_session *session,
			  u64 user_data)
{
	int ret;

	ret = session_try_sample(session, user_data);
	if (ret <= 0)
		return ret;

	panthor_perf_fw_request_sample(&perf->sampler);

	return 0;
}

static int session_destroy(struct panthor_perf *perf, struct panthor_perf_session *session)
{
	int ret = panthor_perf_sampler_remove_session(&perf->sampler, session);

	session_put(session);

	return ret;
}

static int session_try_teardown(struct panthor_perf_session *session)
{
	guard(spinlock_irqsave)(&session->state_lock);

	if (session_is_active(session))
		return -EINVAL;

	if (session_is_starting(session) || session_is_stopping(session))
		return -EBUSY;

	return 0;
}

/**
 * panthor_perf_session_teardown - Teardown the session associated with the @sid.
 * @pfile: Open panthor file.
 * @perf: Handle to the perf control structure.
 * @sid: Session identifier.
 *
 * Destroys a stopped session where the last sample has been explicitly consumed
 * or discarded. Active sessions will be ignored.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_teardown(struct panthor_file *pfile, struct panthor_perf *perf, u32 sid)
{
	int err;
	struct panthor_device *ptdev;
	struct panthor_perf_session *session;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "perf", "session_teardown");

	if (!perf)
		return -EOPNOTSUPP;

	ptdev = pfile->ptdev;

	session = session_find(pfile, perf, sid);
	if (IS_ERR_OR_NULL(session))
		return IS_ERR(session) ? PTR_ERR(session) : -EINVAL;

	xa_erase(&perf->sessions, sid);

	err = session_try_teardown(session);
	if (err)
		goto cleanup_restore;

	err = panthor_device_resume_and_get(ptdev);
	if (err)
		goto cleanup_restore;

	err = session_destroy(perf, session);

	pm_runtime_put(ptdev->base.dev);
	session_put(session);

	return err;

cleanup_restore:
	xa_store(&perf->sessions, sid, session, GFP_KERNEL);
	session_put(session);
	return err;
}

/**
 * panthor_perf_session_start - Start sampling on a stopped session.
 * @pfile: Open panthor file.
 * @perf: Handle to the panthor perf control structure.
 * @sid: Session identifier for the desired session.
 * @user_data: An opaque value passed in from userspace.
 *
 * A session counts as stopped when it is created or when it is explicitly stopped after being
 * started. Starting an active session is treated as a no-op.
 *
 * The @user_data parameter will be associated with all subsequent samples for a periodic
 * sampling session and will be ignored for manual sampling ones in favor of the user data
 * passed in the PERF_CONTROL.SAMPLE ioctl call.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_start(struct panthor_file *pfile, struct panthor_perf *perf,
		u32 sid, u64 user_data)
{
	struct panthor_perf_session *session = session_find(pfile, perf, sid);
	int err;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "perf", "session_start");

	if (IS_ERR_OR_NULL(session))
		return IS_ERR(session) ? PTR_ERR(session) : -EINVAL;

	err = session_start(perf, session, user_data);

	session_put(session);

	return err;
}

/**
 * panthor_perf_session_stop - Stop sampling on an active session.
 * @pfile: Open panthor file.
 * @perf: Handle to the panthor perf control structure.
 * @sid: Session identifier for the desired session.
 * @user_data: An opaque value passed in from userspace.
 *
 * A session counts as active when it has been explicitly started via the PERF_CONTROL.START
 * ioctl. Stopping a stopped session is treated as a no-op.
 *
 * To ensure data is not lost when sampling is stopping, there must always be at least one slot
 * available for the final automatic sample, and the stop command will be rejected if there is not.
 *
 * The @user_data will always be associated with the final sample.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_stop(struct panthor_file *pfile, struct panthor_perf *perf,
		u32 sid, u64 user_data)
{
	struct panthor_perf_session *session = session_find(pfile, perf, sid);
	int err;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "perf", "session_stop");

	if (IS_ERR_OR_NULL(session))
		return IS_ERR(session) ? PTR_ERR(session) : -EINVAL;

	err = session_stop(perf, session, user_data);

	session_put(session);

	return err;
}

/**
 * panthor_perf_session_sample - Request a sample on a manual sampling session.
 * @pfile: Open panthor file.
 * @perf: Handle to the panthor perf control structure.
 * @sid: Session identifier for the desired session.
 * @user_data: An opaque value passed in from userspace.
 *
 * Only an active manual sampler is permitted to request samples directly. Failing to meet either
 * of these conditions will cause the sampling request to be rejected. Requesting a manual sample
 * with a full ringbuffer will see the request being rejected.
 *
 * The @user_data will always be unambiguously associated one-to-one with the resultant sample.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_session_sample(struct panthor_file *pfile, struct panthor_perf *perf,
		u32 sid, u64 user_data)
{
	struct panthor_perf_session *session = session_find(pfile, perf, sid);
	int err;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "perf", "session_sample");

	if (IS_ERR_OR_NULL(session))
		return IS_ERR(session) ? PTR_ERR(session) : -EINVAL;

	err = session_sample(perf, session, user_data);

	session_put(session);

	return err;
}

static bool panthor_perf_file_has_sessions(struct panthor_perf *perf, struct panthor_file *pfile)
{
	struct panthor_perf_session *session;
	bool has_sessions = false;
	unsigned long sid;

	xa_lock(&perf->sessions);
	xa_for_each(&perf->sessions, sid, session) {
		if (session->pfile == pfile) {
			has_sessions = true;
			break;
		}
	}
	xa_unlock(&perf->sessions);

	return has_sessions;
}

/**
 * panthor_perf_session_destroy - Destroy a sampling session associated with the @pfile.
 * @perf: Handle to the panthor perf control structure.
 * @pfile: The file being closed.
 *
 * Must be called when the corresponding userspace process is destroyed and cannot close its
 * own sessions. As such, we offer no guarantees about data delivery.
 */
void panthor_perf_session_destroy(struct panthor_file *pfile, struct panthor_perf *perf)
{
	int ret;
	bool resumed;
	unsigned long sid;
	struct panthor_device *ptdev;
	struct panthor_perf_session *session;

	if (!pfile || !perf)
		return;

	/*
	 * Post-close is called for every panthor file, but most files never
	 * create perf sessions. Avoid waking the device just to discover that
	 * there is nothing to tear down, especially when runtime resume may have
	 * to wait for arbitration/GPU grant.
	 */
	if (!panthor_perf_file_has_sessions(perf, pfile))
		return;

	ptdev = pfile->ptdev;

	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		drm_err(&ptdev->base,
			"Could not resume device to teardown sessions, err = %d", ret);
	resumed = !ret;

	trace_panthor_device_generic_work_guard(ptdev, "perf", "session_destroy");

	if (resumed) {
		ret = sampler_disable(&perf->sampler);
		if (ret)
			drm_err(&ptdev->base, "could not disable sampler on session destroy!");
	}

	/*
	 * Always detach sessions from KMD'internal state. If resume failed, skip
	 * sampler_disable()/sampler_enable(), as it requires the FW
	 * interface to be available.
	 */
	xa_for_each(&perf->sessions, sid, session) {
		if (session->pfile == pfile) {
			sampler_detach_client(&perf->sampler, session);
			xa_erase(&perf->sessions, sid);
			session_put(session);
		}
	}

	if (resumed) {
		ret = sampler_enable(&perf->sampler);
		if (ret)
			drm_err(&ptdev->base, "Could not enable sampler after session destroy!");

		pm_runtime_put(ptdev->base.dev);
	}
}

/**
 * panthor_perf_suspend - Prepare the performance counter subsystem for system suspend.
 * @ptdev: Panthor device.
 *
 * Indicate to the performance counters that the system is suspending.
 *
 * This function must not be used to handle MCU power state transitions: just before MCU goes
 * from on to any inactive state, an automatic sample will be performed by the firmware, and
 * the performance counter firmware state will be restored on warm boot.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_suspend(struct panthor_device *ptdev)
{
	struct panthor_perf *perf = ptdev->perf;
	struct panthor_perf_sampler *sampler;

	if (!perf)
		return 0;

	sampler = &ptdev->perf->sampler;

	scoped_guard(spinlock_irqsave, &sampler->pend_lock)
		sampler->suspend_time_ns = ktime_get_raw_ns();

	atomic_set(&sampler->suspended, 1);

	if (!sampler_has_clients(sampler))
		return 0;

	WRITE_ONCE(sampler->periodic_sampling.prev_interval_ns,
			READ_ONCE(sampler->periodic_sampling.interval_ns));
	panthor_perf_sampler_reprogram_timer(sampler, PANTHOR_PERF_WATCHDOG_INTERVAL_NS);

	return 0;
}

/**
 * panthor_perf_resume - Resume the performance counter subsystem after system resumption.
 * @ptdev: Panthor device.
 *
 * Indicate to the performance counters that the system has resumed. This must not be used
 * to handle MCU state transitions, for the same reasons as detailed in the kerneldoc for
 * @panthor_perf_suspend.
 *
 * Return: 0 on success, negative error code on failure.
 */
int panthor_perf_resume(struct panthor_device *ptdev)
{
	struct panthor_perf *perf = ptdev->perf;
	struct panthor_perf_sampler *sampler;

	if (!perf)
		return 0;

	sampler = &ptdev->perf->sampler;

	if (!sampler_has_clients(sampler))
		return 0;

	scoped_guard(spinlock_irqsave, &sampler->pend_lock)
		sampler->resume_time_ns = ktime_get_raw_ns();

	atomic_set(&sampler->suspended, 0);

	flush_work(&sampler->sample_work);

	panthor_perf_sampler_reprogram_timer(sampler,
			READ_ONCE(sampler->periodic_sampling.prev_interval_ns));
	panthor_perf_fw_request_sample(sampler);

	return 0;
}

/**
 * panthor_perf_unplug - Terminate the performance counter subsystem.
 * @ptdev: Panthor device.
 *
 * This function will terminate the performance counter control structures and any remaining
 * sessions, after waiting for any pending interrupts.
 */
void panthor_perf_unplug(struct panthor_device *ptdev)
{
	struct panthor_perf *perf = ptdev->perf;

	if (!perf)
		return;

	if (!xa_empty(&perf->sessions)) {
		unsigned long sid;
		struct panthor_perf_session *session;

		drm_err(&ptdev->base,
				"Performance counter sessions active when unplugging the driver!");

		xa_for_each(&perf->sessions, sid, session)
			session_destroy(perf, session);
	}

	xa_destroy(&perf->sessions);

	panthor_perf_sampler_term(&perf->sampler);

	kfree(ptdev->perf);

	ptdev->perf = NULL;
}

void panthor_perf_pre_reset(struct panthor_device *ptdev)
{
	struct panthor_perf_sampler *sampler;

	if (!ptdev || !ptdev->perf)
		return;

	sampler = &ptdev->perf->sampler;

	sampler_disable(sampler);
}

void panthor_perf_post_reset(struct panthor_device *ptdev)
{
	struct panthor_perf_sampler *sampler;

	if (!ptdev || !ptdev->perf)
		return;

	sampler = &ptdev->perf->sampler;

	sampler_enable(sampler);
}

void panthor_perf_prepare(struct panthor_device *ptdev)
{
	struct panthor_perf_sampler *sampler;

	if (!ptdev || !ptdev->perf)
		return;

	sampler = &ptdev->perf->sampler;

	if (!sampler_has_clients(sampler) ||
		atomic_read(&sampler->disabled))
		return;

	panthor_perf_sampler_cancel_timer(sampler);
	disable_work_sync(&sampler->sample_work);
}

void panthor_perf_complete(struct panthor_device *ptdev)
{
	struct panthor_perf_sampler *sampler;

	if (!ptdev || !ptdev->perf)
		return;

	sampler = &ptdev->perf->sampler;

	if (!sampler_has_clients(sampler) ||
		atomic_read(&sampler->disabled))
		return;

	enable_work(&sampler->sample_work);
	panthor_perf_sampler_recompute_timer(sampler);
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST) && !IS_ENABLED(CONFIG_DRM_PANTHOR_FW_SCHED)
#include "tests/panthor_perf.c"
#endif
