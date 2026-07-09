/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. */

#ifndef __PANTHOR_SCHED_COMMON_H__
#define __PANTHOR_SCHED_COMMON_H__

#include <drm/drm_exec.h>
#include <drm/gpu_scheduler.h>
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "panthor_device.h"
#include "panthor_fw.h"
#include "panthor_fw_common.h"
#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
#include "csf/panthor_fw.h"
#include "csf/panthor_fw_iface.h"
#else
#include "am/panthor_fw.h"
#include "am/panthor_fw_iface.h"
#endif
#include "panthor_gem.h"

#ifdef CONFIG_DRM_PANTHOR_JOB_TIMEOUT_MS
#define JOB_TIMEOUT_MS                          CONFIG_DRM_PANTHOR_JOB_TIMEOUT_MS
#else
#define JOB_TIMEOUT_MS                          4500
#endif

#define MAX_CSG_PRIO                            0xf

/* Scheduler kthread pending work item indicators. */
#define PANTHOR_SCHED_WORK_FW_EVENTS            BIT(0)
#define PANTHOR_SCHED_WORK_TICK                 BIT(1)
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
#define PANTHOR_SCHED_WORK_GROUP_POOL_SYNC_UPDATE BIT(2)
#define PANTHOR_SCHED_WORK_GROUP_TILER_OOM      BIT(3)
#endif

struct panthor_group;
struct task_struct;
struct panthor_vm_fault;

/**
 * struct panthor_csg_slot - Command stream group slot
 *
 * This represents a FW slot for a scheduling group.
 */
struct panthor_csg_slot {
	/** @group: Scheduling group bound to this slot. */
	struct panthor_group *group;

	/** @priority: Group priority. */
	u8 priority;

	/**
	 * @idle: True if the group bound to this slot is idle.
	 *
	 * A group is idle when it has nothing waiting for execution on
	 * all its queues, or when queues are blocked waiting for something
	 * to happen (synchronization object).
	 */
	bool idle;

	/** @req_start_time: Time when request was sent. */
	u64 req_start_time;

	/** @req_pending_time: Time the request is pending. */
	u64 req_pending_time;
};

/**
 * enum panthor_csg_priority - Group priority
 */
enum panthor_csg_priority {
	/** @PANTHOR_CSG_PRIORITY_LOW: Low priority group. */
	PANTHOR_CSG_PRIORITY_LOW = 0,

	/** @PANTHOR_CSG_PRIORITY_MEDIUM: Medium priority group. */
	PANTHOR_CSG_PRIORITY_MEDIUM,

	/** @PANTHOR_CSG_PRIORITY_HIGH: High priority group. */
	PANTHOR_CSG_PRIORITY_HIGH,

	/**
	 * @PANTHOR_CSG_PRIORITY_RT: Real-time priority group.
	 *
	 * Real-time priority allows one to preempt scheduling of other
	 * non-real-time groups. When such a group becomes executable,
	 * it will evict the group with the lowest non-rt priority if
	 * there's no free group slot available.
	 */
	PANTHOR_CSG_PRIORITY_RT,

	/** @PANTHOR_CSG_PRIORITY_COUNT: Number of priority levels. */
	PANTHOR_CSG_PRIORITY_COUNT,
};

/**
 * struct panthor_scheduler - Object used to manage the scheduler
 */
struct panthor_scheduler {
	/** @ptdev: Device. */
	struct panthor_device *ptdev;

	/**
	 * @group_handles: Xarray used to reserve device-wide group handles.
	 */
	struct xarray group_handles;

	/**
	 * @next_group_handle: Next device-wide group handle allocation hint.
	 */
	u32 next_group_handle;

	/**
	 * @wq: Workqueue used by our internal scheduler logic and
	 * drm_gpu_scheduler.
	 *
	 * Used for group update processing and passed to the drm_gpu_scheduler
	 * instances embedded in panthor_queue.
	 */
	struct workqueue_struct *wq;

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	/**
	 * @heap_alloc_wq: Workqueue used to schedule tiler_oom works.
	 *
	 * We have a queue dedicated to heap chunk allocation works to avoid
	 * blocking the rest of the scheduler if the allocation tries to
	 * reclaim memory.
	 */
	struct workqueue_struct *heap_alloc_wq;
#endif

	/**
	 * @tick_timer: Timer used to trigger a scheduling tick.
	 *
	 * The scheduler tick itself runs from panthor_scheduler::kthread.
	 */
	struct timer_list tick_timer;

	/**
	 * @interrupt_lock: Lock protecting scheduler state updated from IRQ/timer paths.
	 *
	 * Protects the scheduler tick timer state, and, when firmware scheduling is
	 * enabled, pending per-object kthread work lists.
	 */
	spinlock_t interrupt_lock;

	/**
	 * @tick_disable_count: Nesting count for scheduler tick timer disabling.
	 *
	 * New scheduler tick requests are dropped while this count is non-zero.
	 */
	u32 tick_disable_count;

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	/**
	 * @sync_upd_work: Work used to process synchronization object updates.
	 *
	 * We use this work to unblock queues/groups that were waiting on a
	 * synchronization object.
	 */
	struct work_struct sync_upd_work;
#endif

	/**
	 * @kthread: Scheduler kthread used to process FW events, scheduling ticks,
	 * and FW-scheduler sync updates.
	 *
	 * Even if the interrupt is threaded, we need any event processing
	 * that require taking the panthor_scheduler::lock to be processed
	 * outside the interrupt path. Since most of the event processing requires
	 * taking this lock, we delegate all FW event processing to this kthread.
	 */
	struct task_struct *kthread;

	/** @kthread_signal: Completion used to wake the scheduler kthread. */
	struct completion kthread_signal;

	/** @sched_waitqueue: Waitqueue used to wait for scheduler state changes. */
	wait_queue_head_t sched_waitqueue;

	/** @kthread_running: Whether the scheduler kthread should keep running. */
	atomic_t kthread_running;

	/**
	 * @kthread_active: Whether the scheduler kthread is currently processing work.
	 *
	 * Used by kthread work cancellation helpers to wait for in-flight kthread
	 * work handling after the relevant pending work flags have been cleared.
	 */
	atomic_t kthread_active;

	/**
	 * @pending_kthread_work: Bitmask encoding pending scheduler kthread work.
	 *
	 * Bits are defined by PANTHOR_SCHED_WORK_* flags. This is updated with atomic
	 * RMW operations so multiple producers can enqueue work concurrently.
	 */
	atomic_t pending_kthread_work;

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	/**
	 * @pending_group_tiler_oom_work: Groups with pending tiler OOM work.
	 */
	struct list_head pending_group_tiler_oom_work;

	/**
	 * @pending_group_pool_sync_upd_work: Group pools with pending sync update work.
	 */
	struct list_head pending_group_pool_sync_upd_work;
#endif

	/**
	 * @fw_events: Bitmask accumulating pending FW events.
	 */
	atomic_t fw_events;

	/**
	 * @resched_target: When the next tick should occur.
	 *
	 * Expressed in jiffies.
	 */
	u64 resched_target;

	/**
	 * @last_tick: When the last tick occurred.
	 *
	 * Expressed in jiffies.
	 */
	u64 last_tick;

	/** @tick_period: Tick period in jiffies. */
	u64 tick_period;

	/** @job_timeout: Job timeout in jiffies. */
	u64 job_timeout;

	/** @job_timeout_lock: Lock protecting access to @job_timeout */
	struct rw_semaphore job_timeout_lock;

	/**
	 * @lock: Lock protecting access to all the scheduler fields.
	 *
	 * Should be taken in the tick work, the irq handler, and anywhere the @groups
	 * fields are touched.
	 */
	struct mutex lock;

	/** @groups: Various lists used to classify groups. */
	struct {
		/**
		 * @groups.runnable: Runnable group lists.
		 *
		 * When a group has queues that want to execute something,
		 * its panthor_group::run_node should be inserted here.
		 *
		 * One list per-priority.
		 */
		struct list_head runnable[PANTHOR_CSG_PRIORITY_COUNT];

		struct list_head running[PANTHOR_CSG_PRIORITY_COUNT];

		/**
		 * @groups.idle: Idle group lists.
		 *
		 * When all queues of a group are idle (either because they
		 * have nothing to execute, or because they are blocked), the
		 * panthor_group::run_node field should be inserted here.
		 *
		 * One list per-priority.
		 */
		struct list_head idle[PANTHOR_CSG_PRIORITY_COUNT];

		/**
		 * @groups.waiting: List of groups whose queues are blocked on a
		 * synchronization object.
		 *
		 * Insert panthor_group::wait_node here when a group is waiting
		 * for synchronization objects to be signaled.
		 *
		 * This list is evaluated in the @sync_upd_work work.
		 */
		struct list_head waiting;

		s32 nr_runnable;
	} groups;

	/**
	 * @csg_slots: FW command stream group slots.
	 */
	struct panthor_csg_slot *csg_slots;

	/** @csg_slot_inuse_mask: Bitmask indicating which CSG slots are currently in use. */
	DECLARE_BITMAP(csg_slot_inuse_mask, MAX_CSGS);

	/**
	 * @csg_slot_term_pending_mask: Bitmask indicating which CSG slots have termination
	 * pending.
	 */
	DECLARE_BITMAP(csg_slot_term_pending_mask, MAX_CSGS);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	/**
	 * @user_db_pending_mask: Bitmask indicating which User doorbells need
	 *                        to be rung on GPU resume.
	 */
	DECLARE_BITMAP(user_db_pending_mask, MAX_DOORBELLS);
#endif

	/**
	 * @csg_slot_pending_state_change_mask: Bitmask indicating which CSG slots have a pending
	 * request.
	 */
	DECLARE_BITMAP(csg_slot_pending_state_change_mask, MAX_CSGS);

	/** @csg_slot_count: Number of command stream group slots exposed by the FW. */
	u32 csg_slot_count;

	/** @cs_slot_count: Number of command stream slot per group slot exposed by the FW. */
	u32 cs_slot_count;

	/** @as_slot_count: Number of address space slots supported by the MMU. */
	u32 as_slot_count;

	/** @used_csg_slot_count: Number of command stream group slot currently used. */
	u32 used_csg_slot_count;

	/** @sb_slot_count: Number of scoreboard slots. */
	u32 sb_slot_count;

	/**
	 * @might_have_idle_groups: True if an active group might have become idle.
	 *
	 * This will force a tick, so other runnable groups can be scheduled if one
	 * or more active groups became idle.
	 */
	bool might_have_idle_groups;

	/** @pm: Power management related fields. */
	struct {
		/** @pm.has_ref: True if the scheduler owns a runtime PM reference. */
		bool has_ref;
	} pm;

	/** @reset: Reset related fields. */
	struct {
		/** @lock: Lock protecting the other reset fields. */
		struct mutex lock;

		/**
		 * @reset.in_progress: True if a reset is in progress.
		 *
		 * Set to true in panthor_sched_pre_reset() and back to false in
		 * panthor_sched_post_reset().
		 */
		atomic_t in_progress;

		/**
		 * @reset.stopped_groups: List containing all groups that were stopped
		 * before a reset.
		 *
		 * Insert panthor_group::run_node in the pre_reset path.
		 */
		struct list_head stopped_groups;
	} reset;

	/** @csg_reclaim_work: Work structure for handling CSG resource reclamation. */
	struct delayed_work csg_reclaim_work;

	/**
	 * @reclaim_timer_min_empty_ms: Minimum time in milliseconds before reclaim timer
	 * triggers when CSG slots are empty.
	 */
	u32 reclaim_timer_min_empty_ms;

	/** @suspended: Indicates if the scheduler is currently suspended. */
	bool suspended;

	/** @suspended_ts: Timestamp when the scheduler was suspended. */
	u64 suspended_ts;

	/** @suspended_time_ns: Total time in nanoseconds the scheduler has been suspended. */
	u64 suspended_time_ns;

	/** @protm_enter_pending: GPU enter protected mode request is pending */
	bool protm_enter_pending;

	/** @protected_mode: Is GPU in protected mode */
	bool protected_mode;

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	/** @active_protm_group: Group in protected mode */
	struct panthor_group *active_protm_group;
#endif
};

struct panthor_queue_event {
	/** @link: Link to a list of Panthor event errors. */
	struct list_head link;

	/** @event: The event containing all of the fault/fatal metadata. */
	struct drm_panthor_queue_event event;
};

/**
 * struct panthor_queue - Execution queue
 */
struct panthor_queue {
	/** @scheduler: DRM scheduler used for this queue. */
	struct drm_gpu_scheduler scheduler;

	/** @entity: DRM scheduling entity used for this queue. */
	struct drm_sched_entity entity;

	/**
	 * @remaining_time: Time remaining before the job timeout expires.
	 *
	 * The job timeout is suspended when the queue is not scheduled by the
	 * FW. Every time we suspend the timer, we need to save the remaining
	 * time so we can restore it later on.
	 */
	unsigned long remaining_time;

	/** @timeout_suspended: True if the job timeout was suspended. */
	bool timeout_suspended;

	/**
	 * @ringbuf_offset: file offset user space can use to map the ring buffer
	 *
	 * Only valid when group is created with DRM_PANTHOR_GROUP_CREATE_USER_SUBMIT
	 */
	u64 ringbuf_offset;

	/**
	 * @trace_buffer_mmap_offset: file offset user space can use to map trace buffer
	 *
	 * Only valid when group is created with DRM_PANTHOR_GROUP_CREATE_USER_SUBMIT
	 */
	u64 trace_buffer_mmap_offset;

	/**
	 * @trace_buffer_offset_ptr: address of the offset variable
	 *
	 * Only valid when group is created with DRM_PANTHOR_GROUP_CREATE_USER_SUBMIT
	 */
	u64 trace_buffer_offset_ptr;

	/**
	 * @trace_event_size: size of trace events stored in the trace buffer
	 *
	 * The size is in log2(bytes), and is limited to 4 bits.
	 *
	 * Only valid when group is created with DRM_PANTHOR_GROUP_CREATE_USER_SUBMIT
	 */
	u8 trace_event_size;

	/**
	 * @trace_event_state: state to record with each trace event
	 *
	 * A bitset where each set bit represents a state element that is recorded
	 * in the trace buffer with every trace event.
	 *
	 * Only valid when group is created with DRM_PANTHOR_GROUP_CREATE_USER_SUBMIT
	 */
	u8 trace_event_state;

	/**
	 * @priority: Priority of the queue inside the group.
	 *
	 * Must be less than 16 (Only 4 bits available).
	 */
	u8 priority;
#define CSF_MAX_QUEUE_PRIO	GENMASK(3, 0)

	/** @ringbuf_size: Size of the queue ringbuffer. */
	u32 ringbuf_size;

	/** @ringbuf: Command stream ring-buffer. */
	struct panthor_kernel_bo *ringbuf;

	/** @tracebuf: Command stream trace ring-buffer. */
	struct panthor_kernel_bo *tracebuf;

	/** @iface: Firmware interface. */
	struct {
		/** @iface.mem: FW memory allocated for this interface. */
		struct panthor_kernel_bo *mem;

		/** @iface.input: Input interface. */
		struct panthor_fw_ringbuf_input_iface *input;

		/** @iface.output: Output interface. */
		const struct panthor_fw_ringbuf_output_iface *output;

		/** @iface.input_fw_va: FW virtual address of the input interface buffer. */
		u32 input_fw_va;

		/** @iface.output_fw_va: FW virtual address of the output interface buffer. */
		u32 output_fw_va;
	} iface;

	/** @oom_data: data related to out-of-memory (OOM) conditions. */
	struct {
		/**
		 * @oom_data.heap_address: 64-bit address pointing to the memory heap used by the
		 * scheduler.
		 */
		u64 heap_address;

		/**
		 * @oom_data.renderpasses_in_flight: Number of render passes currently being
		 * processed or executed.
		 */
		u32 renderpasses_in_flight;

		/**
		 * @oom_data.pending_frag_count: Count of fragment jobs that are pending execution.
		 */
		u32 pending_frag_count;
	} oom_data;

	/**
	 * @syncwait: Stores information about the synchronization object this
	 * queue is waiting on.
	 */
	struct {
		/** @syncwait.gpu_va: GPU address of the synchronization object. */
		u64 gpu_va;

		/** @syncwait.offset: Offset of the synchronization object. */
		u64 offset;

		/** @syncwait.ref: Reference value to compare against. */
		u64 ref;

		/** @syncwait.gt: True if this is a greater-than test. */
		bool gt;

		/** @syncwait.sync64: True if this is a 64-bit sync object. */
		bool sync64;

		/** @syncwait.syncobj: Wrapper for the syncobj in memory */
		struct panthor_syncobj *syncobj;
	} syncwait;

	/** @fence_ctx: Fence context fields. */
	struct {
		/**
		 * @fence_ctx.lock: Used to protect access to all fences allocated by
		 * this context.
		 */
		spinlock_t lock;

		/**
		 * @fence_ctx.id: Fence context ID.
		 *
		 * Allocated with dma_fence_context_alloc().
		 */
		u64 id;

		/** @fence_ctx.seqno: Sequence number of the last initialized fence. */
		atomic64_t seqno;

		/**
		 * @fence_ctx.last_fence: Fence of the last submitted job.
		 *
		 * We return this fence when we get an empty command stream.
		 * This way, we are guaranteed that all earlier jobs have completed
		 * when drm_sched_job::s_fence::finished without having to feed
		 * the CS ring buffer with a dummy job that only signals the fence.
		 */
		struct dma_fence *last_fence;

		/**
		 * @fence_ctx.in_flight_jobs: List containing all in-flight jobs.
		 *
		 * Used to keep track and signal panthor_job::done_fence when the
		 * synchronization object attached to the queue is signaled.
		 */
		struct list_head in_flight_jobs;
	} fence_ctx;

	/** @profiling: Job profiling data slots and access information. */
	struct {
		/** @profiling.slots: Kernel BO holding the slots. */
		struct panthor_kernel_bo *slots;

		/** @profiling.slot_count: Number of jobs ringbuffer can hold at once. */
		u32 slot_count;

		/** @profiling.seqno: Index of the next available profiling information slot. */
		u32 seqno;
	} profiling;

	/** @rcu: For safe freeing of exported dma fences */
	struct rcu_head rcu;

	/** @events: List of fault or fatal events reported on this queue. */
	struct list_head events;
};

/**
 * enum panthor_group_state - Scheduling group state.
 */
enum panthor_group_state {
	/** @PANTHOR_CS_GROUP_CREATED: Group was created, but not scheduled yet. */
	PANTHOR_CS_GROUP_CREATED,

	/** @PANTHOR_CS_GROUP_STARTING: Group start request sent, but not active. */
	PANTHOR_CS_GROUP_STARTING,

	/** @PANTHOR_CS_GROUP_RESUMING: Group resume request sent, but not active. */
	PANTHOR_CS_GROUP_RESUMING,

	/** @PANTHOR_CS_GROUP_ACTIVE: Group is currently scheduled. */
	PANTHOR_CS_GROUP_ACTIVE,

	/** @PANTHOR_CS_GROUP_SUSPENDING: Group suspend request sent, but not suspended. */
	PANTHOR_CS_GROUP_SUSPENDING,

	/**
	 * @PANTHOR_CS_GROUP_SUSPENDED: Group was scheduled at least once, but is
	 * inactive/suspended right now.
	 */
	PANTHOR_CS_GROUP_SUSPENDED,

	/** @PANTHOR_CS_GROUP_TERMINATING: Group terminate request sent, but not terminated. */
	PANTHOR_CS_GROUP_TERMINATING,

	/**
	 * @PANTHOR_CS_GROUP_TERMINATED: Group was terminated.
	 *
	 * Can no longer be scheduled. The only allowed action is a destruction.
	 */
	PANTHOR_CS_GROUP_TERMINATED,

	/**
	 * @PANTHOR_CS_GROUP_UNKNOWN_STATE: Group is an unknown state.
	 *
	 * The FW returned an inconsistent state. The group is flagged unusable
	 * and can no longer be scheduled. The only allowed action is a
	 * destruction.
	 *
	 * When that happens, we also schedule a FW reset, to start from a fresh
	 * state.
	 */
	PANTHOR_CS_GROUP_UNKNOWN_STATE,
};

/**
 * struct panthor_group - Scheduling group object
 */
struct panthor_group {
	/** @refcount: Reference count */
	struct kref refcount;

	/** @ptdev: Device. */
	struct panthor_device *ptdev;

	/** @pfile: associated panthor_file */
	struct panthor_file *pfile;

	/** @gid: Per-file group pool ID used to derive mmap offsets for the group. */
	u32 gid;

	/**
	 * @handle: Device-wide handle returned to user space.
	 */
	u32 handle;

	/** @vm: VM bound to the group. */
	struct panthor_vm *vm;

	/** @priv: Private data associated with the group */
	void *priv;

	/** @compute_core_mask: Mask of shader cores that can be used for compute jobs. */
	u64 compute_core_mask;

	/** @fragment_core_mask: Mask of shader cores that can be used for fragment jobs. */
	u64 fragment_core_mask;

	/** @tiler_core_mask: Mask of tiler cores that can be used for tiler jobs. */
	u64 tiler_core_mask;

	/** @neural_core_mask: Mask of neural cores that can be used for neural jobs. */
	u64 neural_core_mask;

	/** @max_compute_cores: Maximum number of shader cores used for compute jobs. */
	u8 max_compute_cores;

	/** @max_fragment_cores: Maximum number of shader cores used for fragment jobs. */
	u8 max_fragment_cores;

	/** @max_tiler_cores: Maximum number of tiler cores used for tiler jobs. */
	u8 max_tiler_cores;

	/** @max_neural_cores: Maximum number of neural cores used for neural jobs. */
	u8 max_neural_cores;

	/** @comp_pri_threshold: Compute iterator prioritization threshold. */
	u8 comp_pri_threshold;

	/** @comp_pri_ratio: Compute iterator prioritization ratio. */
	u8 comp_pri_ratio;

	/** @fragment_limit: Task limit for fragment endpoints. */
	u8 fragment_limit;

	/** @priority: Group priority (check panthor_csg_priority). */
	u8 priority;

	/** @user_submit: true if user space controls submission */
	bool user_submit;

	/** @uses_tracebuf: true if the group has trace buffers enabled */
	bool uses_tracebuf;

	/**
	 * @user_tiler_oom_handler_enabled: true if user space enabled the exception
	 * handler for tiler_oom exception.
	 */
	bool user_tiler_oom_handler_enabled;

	/** @blocked_queues: Bitmask reflecting the blocked queues. */
	u32 blocked_queues;

	/** @idle_queues: Bitmask reflecting the idle queues. */
	u32 idle_queues;

	/** @fatal_lock: Lock used to protect access to fatal fields. */
	spinlock_t fatal_lock;

	/** @fatal_queues: Bitmask reflecting the queues that hit a fatal exception. */
	u32 fatal_queues;

	/**
	 * @fault_queues: Bitmask reflecting the queues that hit a fault exception.
	 *
	 * The field is reset when a DRM_IOCTL_PANTHOR_GROUP_GET_STATE ioctl
	 * is used to get the group's state.
	 */
	u32 fault_queues;

	/** @protm_queues: Bitmask reflecting the queues that are waiting on a CS_PROTM_PENDING. */
	u32 protm_queues;

	/** @queue_count: Number of queues in this group. */
	u32 queue_count;

	/** @queues: Queues owned by this group. */
	struct panthor_queue *queues[MAX_CS_PER_CSG];

	/** @trace_index_buffer: Command stream group trace index buffer. */
	struct panthor_kernel_bo *trace_index_buffer;

	/** @trace_index_buffer_mmap_offset: Command stream group trace index buffer mmap offset. */
	u64 trace_index_buffer_mmap_offset;

	/**
	 * @csg_id: ID of the FW group slot.
	 *
	 * -1 when the group is not scheduled/active.
	 */
	int csg_id;

	/** @aid: Application ID used for power/gpu_work_period tracepoint. */
	u32 aid;

	/**
	 * @doorbell_id: Doorbell assigned to this group.
	 *
	 * Right now, all queues share the same doorbell, and the doorbell ID
	 * is assigned from the FW CSG slot when the group is bound. But we might
	 * decide to provide fine grained doorbell assignment at some point, so
	 * don't have to wake up all queues in a group every time one of them is
	 * updated.
	 */
	u8 doorbell_id;

	/**
	 * @destroyed: True when the group has been destroyed.
	 *
	 * If a group is destroyed it becomes useless: no further jobs can be submitted
	 * to its queues. We simply wait for all references to be dropped so we can
	 * release the group object.
	 */
	bool destroyed;

	/**
	 * @timedout: True when a timeout occurred on any of the queues owned by
	 * this group.
	 *
	 * Timeouts can be reported by drm_sched or by the FW. If a reset is required,
	 * and the group can't be suspended, this also leads to a timeout. In any case,
	 * any timeout situation is unrecoverable, and the group becomes useless. We
	 * simply wait for all references to be dropped so we can release the group
	 * object.
	 */
	bool timedout;

	/**
	 * @innocent: True when the group becomes unusable because the group suspension
	 * failed during a reset.
	 *
	 * Sometimes the FW was put in a bad state by other groups, causing the group
	 * suspension happening in the reset path to fail. In that case, we consider the
	 * group innocent.
	 */
	bool innocent;

	/** @keep_suspended: Flag to indicate to scheduler not to resume this group. */
	bool keep_suspended;

	/**
	 * @syncobjs: Pool of per-queue synchronization objects.
	 *
	 * One sync object per queue. The position of the sync object is
	 * determined by the queue index.
	 */
	struct panthor_kernel_bo *syncobjs;

	/** @fdinfo: Per-file info exposed through /proc/<process>/fdinfo */
	struct {
		/** @fdinfo.data: Total sampled values for jobs in queues from this group. */
		struct panthor_gpu_usage data;

		/**
		 * @fdinfo.lock: Spinlock to govern concurrent access from drm file's fdinfo
		 * callback and job post-completion processing function
		 */
		spinlock_t lock;

		/** @fdinfo.kbo_sizes: Aggregate size of private kernel BO's held by the group */
		size_t kbo_sizes;
	} fdinfo;

	/** @task_info: Info of current->group_leader that created the group. */
	struct {
		/** @task_info.pid: pid of current->group_leader */
		pid_t pid;

		/** @task_info.comm: comm of current->group_leader */
		char comm[TASK_COMM_LEN];
	} task_info;

	/** @state: Group state. */
	enum panthor_group_state state;

	/**
	 * @suspend_buf: Suspend buffer.
	 *
	 * Stores the state of the group and its queues when a group is suspended.
	 * Used at resume time to restore the group in its previous state.
	 *
	 * The size of the suspend buffer is exposed through the FW interface.
	 */
	struct panthor_kernel_bo *suspend_buf;

	/**
	 * @protm_suspend_buf: Protection mode suspend buffer.
	 *
	 * Stores the state of the group and its queues when a group that's in
	 * protection mode is suspended.
	 *
	 * Used at resume time to restore the group in its previous state.
	 *
	 * The size of the protection mode suspend buffer is exposed through the
	 * FW interface.
	 */
	struct panthor_kernel_bo *protm_suspend_buf;

	/**
	 * @user_io_mem: Pointer to a panthor_kernel_bo structure representing
	 *               the user I/O memory buffer object associated with this context.
	 *               Used for managing user-space accessible memory regions.
	 */
	struct panthor_kernel_bo *user_io_mem;

	/**
	 * @csg_iface_mem: Pointer to a panthor_kernel_bo structure representing the
	 *                 CSG/CS interface memory used for the scheduling of group on FW.
	 *                 The memory is mapped to GPU when the group is bound to a CSG slot,
	 *                 i.e. on a start or resume, and is unmapped when the suspension or
	 *                 termination completes for the group.
	 */
	struct panthor_kernel_bo *csg_iface_mem;

	/**
	 * @dvs_buf: Address and size of scratch memory.
	 *
	 * Used to store intermediate DVS data by the GPU.
	 */
	u64 dvs_buf;


	/** @sync_upd_work: Work used to check/signal job fences. */
	struct work_struct sync_upd_work;

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	/** @tiler_oom_node: Node used to insert the group in the pending tiler OOM list. */
	struct list_head tiler_oom_node;
#else
	/** @tiler_oom_work: Work used to process tiler OOM events happening on this group. */
	struct work_struct tiler_oom_work;
#endif

	/** @term_work: Work used to finish the group termination procedure. */
	struct work_struct term_work;

	/**
	 * @release_work: Work used to release group resources.
	 *
	 * We need to postpone the group release to avoid a deadlock when
	 * the last ref is released in the tick work.
	 */
	struct work_struct release_work;

	/**
	 * @run_node: Node used to insert the group in the
	 * panthor_group::groups::{runnable,idle} and
	 * panthor_group::reset.stopped_groups lists.
	 */
	struct list_head run_node;

	/**
	 * @wait_node: Node used to insert the group in the
	 * panthor_group::groups::waiting list.
	 */
	struct list_head wait_node;

	/** @eventfd_sync_update_ctx: eventfd context to signal on GPU_SYNC_UPDATE */
	struct eventfd_ctx *eventfd_sync_update_ctx;

	/** @eventfd_group_state_ctx: eventfd context to signal on faults */
	struct eventfd_ctx *eventfd_group_state_ctx;

	/** @vm_node: Used to insert the group in the panthor_vm::groups_list. */
	struct list_head vm_node;

	/** @vm_fault: A VM fault has occurred, and the group_fault information is populated. */
	bool vm_fault;

	/**
	 * @fault: A group level fault. Only one fault is reported, as group-level faults
	 *         are always fatal.
	 */
	struct group_fault {
		/** @fault.address: Virtual address of a faulting access, if available. */
		u64 address;

		/** @fault.exception_type: The type of exception that caused the fault. */
		u32 exception_type;

		/**
		 * @fault.access_type: The direction of data transfer that caused the fault,
		 * if known.
		 */
		u32 access_type;

		/** @fault.source_id: ID supplying further data about the source of the fault. */
		u32 source_id;

		/**
		 * @fault.valid_address: Whether the address is valid and should be used. This
		 *                       needs to be explicit because some faults (i.e., GPU
		 *                       faults) do not produce valid GPU addresses.
		 */
		bool valid_address;
	} fault;

	/** @dump_info: Notify to dump information. */
	bool dump_info;
};

/**
 * group_queue_work() - Queue a group work
 * @group: Group to queue the work for.
 * @wname: Work name.
 *
 * Grabs a ref and queue a work item to the scheduler workqueue. If
 * the work was already queued, we release the reference we grabbed.
 *
 * Work callbacks must release the reference we grabbed here.
 */
#define group_queue_work(group, wname) \
	do { \
		group_get(group); \
		if (!queue_work((group)->ptdev->scheduler->wq, &(group)->wname ## _work)) \
			group_put(group); \
	} while (0)

/**
 * sched_queue_work() - Queue a scheduler work.
 * @sched: Scheduler object.
 * @wname: Work name.
 *
 * Queues a scheduler work.
 */
#define sched_queue_work(sched, wname) \
	queue_work((sched)->wq, &(sched)->wname ## _work)

/**
 * sched_queue_delayed_work() - Queue a scheduler delayed work.
 * @sched: Scheduler object.
 * @wname: Work name.
 * @delay: Work delay in jiffies.
 *
 * Queues a scheduler delayed work.
 */
#define sched_queue_delayed_work(sched, wname, delay) \
	mod_delayed_work((sched)->wq, &(sched)->wname ## _work, delay)

/*
 * Mark added on an entry of group pool Xarray to identify if the group has
 * been fully initialized and can be accessed elsewhere in the driver code.
 */
#define GROUP_REGISTERED XA_MARK_1

/**
 * struct panthor_group_pool - Group pool
 *
 * Each file get assigned a group pool.
 */
struct panthor_group_pool {
	/** @xa: Xarray used to manage group handles for this file. */
	struct xarray xa;

	/** @id_xa: Xarray used to assign a pool-local unique ID to groups in the pool. */
	struct xarray id_xa;

	/**
	 * @use_dummy_page_for_glb_user: Flag to indicate if a dummy page should be used for the
	 * global user output block.
	 */
	bool use_dummy_page_for_glb_user;

	/** @glb_user_output_block_vma_node: VMA node for the global user output block. */
	struct drm_vma_offset_node glb_user_output_block_vma_node;

	/** @idle_off_slot_groups: Counter to keep track of number of idle off slot groups. */
	s8 idle_off_slot_groups;

	/** @pfile: File for this group pool */
	struct panthor_file *pfile;

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	/** @sync_upd_node: Node used to insert the group pool in the pending sync update list. */
	struct list_head sync_upd_node;

	/** @sync_upd_destroyed: True if sync update work should no longer be queued. */
	bool sync_upd_destroyed;
#endif
};

/**
 * struct panthor_job - Used to manage GPU job
 */
struct panthor_job {
	/** @base: Inherit from drm_sched_job. */
	struct drm_sched_job base;

	/** @refcount: Reference count. */
	struct kref refcount;

	/** @group: Group of the queue this job will be pushed to. */
	struct panthor_group *group;

	/** @queue_idx: Index of the queue inside @group. */
	u32 queue_idx;

	/** @call_info: Information about the userspace command stream call. */
	struct {
		/** @call_info.start: GPU address of the userspace command stream. */
		u64 start;

		/** @call_info.size: Size of the userspace command stream. */
		u32 size;

		/**
		 * @call_info.latest_flush: Flush ID at the time the userspace command
		 * stream was built.
		 *
		 * Needed for the flush reduction mechanism.
		 */
		u32 latest_flush;
	} call_info;

	/** @ringbuf: Position of this job is in the ring buffer. */
	struct {
		/** @ringbuf.start: Start offset. */
		u64 start;

		/** @ringbuf.end: End offset. */
		u64 end;
	} ringbuf;

	/**
	 * @node: Used to insert the job in the panthor_queue::fence_ctx::in_flight_jobs
	 * list.
	 */
	struct list_head node;

	/** @done_fence: Fence signaled when the job is finished or cancelled. */
	struct dma_fence *done_fence;

	/** @profiling: Job profiling information. */
	struct {
		/** @profiling.mask: Current device job profiling enablement bitmask. */
		u32 mask;

		/** @profiling.slot: Job index in the profiling slots BO. */
		u32 slot;
	} profiling;
};

#define PANTHOR_DEFINE_EVENT_INFO(__type, __iface_type, __iface_func, __msg, __event)		\
static u32 panthor_queue_set_ ## __type ## _info(struct panthor_device *ptdev,			\
						 struct panthor_group *group,			\
						 struct panthor_queue *queue, u32 csg_id,	\
						 u32 cs_id)					\
{												\
	struct panthor_scheduler *sched = ptdev->scheduler;					\
	const struct __iface_type *iface = __iface_func(ptdev, csg_id, cs_id);			\
	struct panthor_queue_event *event;							\
												\
	lockdep_assert_held(&sched->lock);							\
												\
	if (!iface || !group || !queue)								\
		return 0;									\
												\
	const u32 exception = iface->__type;							\
	const u64 info = iface->__type ## _info;						\
	const u32 trace_id0 = iface->__type ## _trace_id0;					\
	const u32 trace_id1 = iface->__type ## _trace_id1;					\
	const u32 trace_task = iface->__type ## _trace_task;					\
	const u32 group_handle = group->handle;							\
												\
	if (group->vm_fault) {									\
		drm_err(&ptdev->base, "Suppressing CS_" __msg " on group %d due to faulted VM.",\
			group->handle);								\
		return exception;								\
	}											\
												\
	event = panthor_queue_create_event((__event), group_handle, cs_id,			\
					   exception, info, trace_id0, trace_id1,		\
					   trace_task);						\
												\
	if (!IS_ERR(event))									\
		list_add_tail(&event->link, &queue->events);					\
	else											\
		drm_err(&ptdev->base, "Could not send fault notification, err = %ld",		\
			PTR_ERR(event));							\
												\
	drm_warn(&ptdev->base,									\
		 "CS_" __msg ": pid=%d, comm=%s\n"						\
		 "CSG slot %d CS slot: %d\n"							\
		 "CS_" __msg  ".EXCEPTION_TYPE: 0x%x (%s)\n"					\
		 "CS_" __msg  ".EXCEPTION_DATA: 0x%x\n"						\
		 "CS_" __msg  "_INFO.EXCEPTION_DATA: 0x%llx\n"					\
		 "CS_" __msg  "_TRACE_ID0: 0x%x\n"						\
		 "CS_" __msg  "_TRACE_ID1: 0x%x\n"						\
		 "CS_" __msg  "_TRACE_TASK: 0x%x\n",						\
		 group->task_info.pid, group->task_info.comm,					\
		 csg_id, cs_id,									\
		 (unsigned int)CS_EXCEPTION_TYPE(exception),					\
		 panthor_exception_name(ptdev, CS_EXCEPTION_TYPE(exception)),			\
		 (unsigned int)CS_EXCEPTION_DATA(exception),					\
		 info,										\
		 trace_id0,									\
		 trace_id1,									\
		 trace_task);									\
												\
	return exception;									\
}

enum panthor_fw_glb_fatal_status {
	GLB_FATAL_STATUS_VALUE_OK,
	GLB_FATAL_STATUS_VALUE_ASSERT,
	GLB_FATAL_STATUS_VALUE_UNEXPECTED_EXCEPTION,
	GLB_FATAL_STATUS_VALUE_HANG,
	GLB_FATAL_STATUS_VALUE_POWER_DELEGATION,
	GLB_FATAL_STATUS_VALUE_UNEXPECTED_REQUEST,
	GLB_FATAL_STATUS_VALUE_CORE_MASK,
	GLB_FATAL_STATUS_VALUE_DMAC_FAILURE,
	GLB_FATAL_STATUS_VALUE_BOUNDSAN_FAULT,
	GLB_FATAL_STATUS_VALUE_STACK_PROTECTOR_FAULT,
	GLB_FATAL_STATUS_VALUE_COUNT
};

extern const char * const group_state_string[];
extern const char *const glb_fatal_status_errors[];

#define TRACE_GET_GROUP_STATE_STR(__group)      \
	((__group)->fatal_queues ? "FATAL" :    \
	 (__group)->fault_queues ? "FAULT" :	\
	 (__group)->timedout	 ? "TIMEDOUT" : \
				   group_state_string[(__group)->state])
#define TRACE_PANTHOR_GROUP_STATE(__group) \
	trace_panthor_group_state((__group)->ptdev, __func__, (__group)->pfile, \
				  (__group)->handle, \
				  (__group)->csg_id, TRACE_GET_GROUP_STATE_STR(__group))

void group_put(struct panthor_group *group);
struct panthor_group *group_get(struct panthor_group *group);
struct panthor_group *group_from_handle(struct panthor_group_pool *pool,
					unsigned long group_handle);
struct panthor_group *group_from_id(struct panthor_group_pool *pool,
				    unsigned long gid);
DEFINE_FREE(group_put,
	struct panthor_group *,
	if (_T)
		group_put(_T));
DEFINE_GUARD(group_ref,
	struct panthor_group *,
	group_get(_T),
	group_put(_T));

void panthor_group_set_timedout(struct panthor_group *group);
void panthor_group_set_fatal(struct panthor_group *group, u32 fatal_mask);
void panthor_group_set_fault(struct panthor_group *group, u32 fault_mask);
void panthor_sched_report_mmu_fault_for_vm_groups(struct panthor_device *ptdev,
						  struct list_head *vm_groups_list,
						  struct panthor_vm_fault *fault);
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
void panthor_group_queue_tiler_oom_work(struct panthor_group *group);
#endif

void csg_slot_sync_update_locked(struct panthor_device *ptdev, u32 csg_id);

bool group_can_run(struct panthor_group *group);
void panthor_group_term(struct panthor_group *group);

int panthor_queue_eval_syncwait(struct panthor_group *group, u8 queue_idx);

void panthor_trace_queue_timedout(struct panthor_group *group);

struct panthor_queue_event *
panthor_queue_create_event(unsigned long event_type, u32 group_handle, u32 cs_id, u32 exception,
			   u64 info, u32 trace_id0, u32 trace_id1, u32 trace_task);

#endif
