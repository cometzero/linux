/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2018 Marty E. Plummer <hanetzer@startmail.com> */
/* Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org> */
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_DEVICE_H__
#define __PANTHOR_DEVICE_H__

#include <linux/atomic.h>
#include <linux/dma-heap.h>
#include <linux/iopoll.h>
#include <linux/limits.h>
#include <linux/regulator/consumer.h>
#include <linux/pm_runtime.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/module.h>
#include <linux/of.h>

#include <drm/drm_device.h>
#include <drm/drm_gem.h>
#include <drm/drm_mm.h>
#include <drm/gpu_scheduler.h>
#include <drm/panthor_drm.h>

struct panthor_aw;
struct panthor_xgs_queue_pool;
struct panthor_csf;
struct panthor_csf_ctx;
struct panthor_device;
struct panthor_pwr;
struct panthor_gpu;
struct panthor_gpu_metrics;
struct panthor_group_pool;
struct panthor_heap_pool;
struct panthor_hw;
struct panthor_job;
struct panthor_mmu;
struct panthor_props;
struct panthor_fw;
struct panthor_perf;
struct panthor_vm;
struct panthor_vm_pool;
#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
struct kunit;
#endif

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/mocks/panthor_mock_dev_printk.h"
#endif

/**
 * struct panthor_policy_group - Panthor policy group object
 */
struct panthor_policy_group {
	/** @id: Identifier for the policy group. */
	u8 id;

	/**
	 * @policy_bits: Bits to be encoded into the PTEs for
	 * pages associated with this policy group
	 */
	u64 policy_bits;
};

/**
 * enum panthor_device_pm_state - PM state
 */
enum panthor_device_pm_state {
	/** @PANTHOR_DEVICE_PM_STATE_SUSPENDED: Device is suspended. */
	PANTHOR_DEVICE_PM_STATE_SUSPENDED = 0,

	/** @PANTHOR_DEVICE_PM_STATE_ACTIVE: Device is active. */
	PANTHOR_DEVICE_PM_STATE_ACTIVE,
};

/**
 * enum panthor_irq_state - IRQ state
 */
enum panthor_irq_state {
	/** @PANTHOR_IRQ_STATE_ACTIVE: IRQ is active and ready to process events. */
	PANTHOR_IRQ_STATE_ACTIVE = 0,
	/** @PANTHOR_IRQ_STATE_PROCESSING: IRQ is currently processing events. */
	PANTHOR_IRQ_STATE_PROCESSING,
	/** @PANTHOR_IRQ_STATE_SUSPENDED: IRQ is suspended. */
	PANTHOR_IRQ_STATE_SUSPENDED,
	/** @PANTHOR_IRQ_STATE_SUSPENDING: IRQ is being suspended. */
	PANTHOR_IRQ_STATE_SUSPENDING,
};

/**
 * struct panthor_irq - IRQ data
 *
 * Used to automate IRQ handling for the 3 different IRQs we have in this driver.
 */
struct panthor_irq {
	/** @ptdev: Panthor device */
	struct panthor_device *ptdev;

	/** @irq: IRQ number. */
	int irq;

	/** @mask: Values to write to xxx_INT_MASK if active. */
	u32 mask;

	/**
	 * @mask_lock: protects modifications to _INT_MASK and @mask.
	 *
	 * In paths where _INT_MASK is updated based on a state
	 * transition/check, it's crucial for the state update/check to be
	 * inside the locked section, otherwise it introduces a race window
	 * leading to potential _INT_MASK inconsistencies.
	 */
	spinlock_t mask_lock;

	/** @state: one of &enum panthor_irq_state reflecting the current state. */
	atomic_t state;
};

/**
 * enum panthor_device_profiling_flags - Profiling state
 */
enum panthor_device_profiling_flags {
	/** @PANTHOR_DEVICE_PROFILING_DISABLED: Profiling is disabled. */
	PANTHOR_DEVICE_PROFILING_DISABLED = 0,

	/** @PANTHOR_DEVICE_PROFILING_CYCLES: Sampling job cycles. */
	PANTHOR_DEVICE_PROFILING_CYCLES = BIT(0),

	/** @PANTHOR_DEVICE_PROFILING_TIMESTAMP: Sampling job timestamp. */
	PANTHOR_DEVICE_PROFILING_TIMESTAMP = BIT(1),

	/** @PANTHOR_DEVICE_PROFILING_ALL: Sampling everything. */
	PANTHOR_DEVICE_PROFILING_ALL =
	PANTHOR_DEVICE_PROFILING_CYCLES |
	PANTHOR_DEVICE_PROFILING_TIMESTAMP,
};

/**
 * enum panthor_clk_domain_id - Clock domain IDs.
 */
enum panthor_clk_domain_id {
	/** @PANTHOR_CLOCKS_CORE_DOMAIN_ID: Core clock domain. */
	PANTHOR_CLOCKS_CORE_DOMAIN_ID = 0,

	/** @PANTHOR_CLOCKS_STACKS_DOMAIN_ID: Stacks clock domain. */
	PANTHOR_CLOCKS_STACKS_DOMAIN_ID,

	/** @PANTHOR_CLOCKS_COREGROUP_DOMAIN_ID: Coregroup clock domain. */
	PANTHOR_CLOCKS_COREGROUP_DOMAIN_ID,

	/** @PANTHOR_CLOCKS_NEURAL_DOMAIN_ID: Neural clock domain. */
	PANTHOR_CLOCKS_NEURAL_DOMAIN_ID,

	/** @PANTHOR_CLOCKS_DOMAIN_MAX: Must be last. */
	PANTHOR_CLOCKS_DOMAIN_MAX,
};

/**
 * struct panthor_clk_domain - Panthor clock domain
 */
struct panthor_clk_domain {
	/** @id: Clock domain identifier. */
	enum panthor_clk_domain_id id;

	/** @clk: Clock. */
	struct clk *clk;

	/** @ptdev: Panthor device. */
	struct panthor_device *ptdev;

	/** @clk_nb: Clock notifier block. */
	struct notifier_block clk_nb;
};

/**
 * struct panthor_gpu_id - Parsed GPU_ID properties
 */
struct panthor_gpu_id {
	/** @arch_major: Architecture major revision */
	u8 arch_major;

	/** @arch_minor: Architecture minor revision */
	u8 arch_minor;

	/** @arch_rev: Architecture patch revision */
	u8 arch_rev;

	/** @product_major: Product identifier */
	u8 product_major;

	/** @version_major: Major release version number */
	u8 version_major;

	/** @version_minor: Minor release version number */
	u8 version_minor;

	/** @version_status: Status of the GPU release */
	u8 version_status;

	/** @arch_id: Composite ID of arch_major, arch_minor and arch_rev */
	u32 arch_id;

	/** @product_id: Composite ID of arch_major and product_major */
	u32 product_id;
};

typedef void (*panthor_reset_info_print_cb)(struct drm_printer *printer, const void *data);
typedef void (*panthor_reset_info_free_cb)(const void *data);

/**
 * struct panthor_reset_info - Description of who and why triggered GPU reset.
 */
struct panthor_reset_info {
	/** @pid: PID of the origin process. */
	pid_t pid;

	/** @task_comm: Name of the origin process. */
	char task_comm[TASK_COMM_LEN];

	/** @print: Callback for printing @data. */
	panthor_reset_info_print_cb print;

	/** @free: Callback for freeing @data. */
	panthor_reset_info_free_cb free;

	/** @data: Private data. */
	void *data;

	/** @file: File reset was triggered from. */
	const char *file;

	/** @line: Line of the file that triggered it. */
	int line;

	/** @func: Name of the function that triggered reset. */
	const char *func;
};

static inline void _panthor_reset_info_init(struct panthor_reset_info *info,
	const char *file, int line, const char *func)
{
	info->pid = -1;
	info->task_comm[0] = 0;
	info->print = NULL;
	info->free = NULL;
	info->data = NULL;
	info->file = file;
	info->line = line;
	info->func = func;
}

#define panthor_reset_info_init(info) _panthor_reset_info_init(info, __FILE__, __LINE__, __func__)

/**
 * struct panthor_sysc_alloc - System cache allocation overrides
 */
struct panthor_sysc_alloc {
	/** @present: True when DT provided SYSC_ALLOC overrides. */
	bool present;

	/** @regs: Encoded values for GPU_CONTROL.SYSC_ALLOC[0..7]. */
	u32 regs[8];
};

/**
 * struct panthor_device - Panthor device
 */
struct panthor_device {
	/** @base: Base drm_device. */
	struct drm_device base;

	/**
	 * @inited: Flag to indicate if device is initialized successfully.
	 *
	 * Will be set when device is successfully registered as DRM device
	 * on probing, unset after device is unregistered on rmmod.
	 */
	bool inited;

	/** @phys_addr: Physical address of the iomem region. */
	phys_addr_t phys_addr;

	/** @iomem: CPU mapping of the IOMEM region. */
	void __iomem *iomem;

	/** @clks: GPU clocks. */
	struct {
		/** @clks.core: Core clock domain. */
		struct panthor_clk_domain core;

		/** @clks.stacks: Stacks clock domain. This clock is optional. */
		struct panthor_clk_domain stacks;

		/** @clks.coregroup: Core group clock domain. This clock is optional. */
		struct panthor_clk_domain coregroup;

		/** @clks.neural: Neural Accelerator clock domain. This clock is optional. */
		struct panthor_clk_domain neural;
	} clks;

	/** @coherent: True if the CPU/GPU are memory coherent. */
	bool coherent;

	/**
	 * @ram_is_direct_mapped: True if the RAM is directly mapped to the GPU.
	 *
	 * Will be set to false when IOMMU is configured in non-identity mode for
	 * the stage 1 translations from IOVA to PA.
	 */
	bool ram_is_direct_mapped;

	/** @gpu_info: GPU information. */
	struct drm_panthor_gpu_info gpu_info;

	/** @props: Parsed GPU properties */
	struct panthor_props *props;

	/** @csif_info: Command stream interface information. */
	struct drm_panthor_csif_info csif_info;

	/** @perf_info: Performance counter interface information. */
	struct drm_panthor_perf_info perf_info;

	/** @instr_info: Debug instrumentation information. */
	struct drm_panthor_instr_info instr_info;

	/** @gpu_id: Parsed GPU_ID properties */
	struct panthor_gpu_id gpu_id;

	/** @aw: Access Window specific data */
	struct panthor_aw *aw;

	/** @hw: GPU specific data */
	struct panthor_hw *hw;

	/** @pwr: Power management data */
	struct panthor_pwr *pwr;

	/** @gpu: GPU management data. */
	struct panthor_gpu *gpu;

	/** @fw: FW management data. */
	struct panthor_fw *fw;

	/**
	 * @fw_glb_iface_lock: Lock protecting access to
	 *                     panthor_fw_global_input_iface fields.
	 *
	 * Needed so we can update the req field concurrently from the interrupt
	 * handler and the scheduler logic.
	 *
	 * TODO: Ideally we'd want to use a cmpxchg() to update the req, but FW
	 * interface sections are mapped uncached/write-combined right now, and
	 * using cmpxchg() on such mappings leads to SError faults. Revisit when
	 * we have 'SHARED' GPU mappings hooked up.
	 */
	spinlock_t fw_glb_iface_lock;

	/**
	 * @fw_cs_iface_lock: Lock protecting access to
	 *                    panthor_fw_cs_input_iface and
	 *                    panthor_fw_csg_input_iface fields.
	 *
	 * Needed so we can update the req field concurrently from the interrupt
	 * handler and the scheduler logic.
	 *
	 * TODO: Ideally we'd want to use a cmpxchg() to update the req, but FW
	 * interface sections are mapped uncached/write-combined right now, and
	 * using cmpxchg() on such mappings leads to SError faults. Revisit when
	 * we have 'SHARED' GPU mappings hooked up.
	 */
	spinlock_t fw_cs_iface_lock;

	/** @mmu: MMU management data. */
	struct panthor_mmu *mmu;

	/** @scheduler: Scheduler management data. */
	struct panthor_scheduler *scheduler;

	/** @devfreq: Device frequency scaling management data. */
	struct panthor_devfreq *devfreq;

	/** @reclaim: Reclaim related stuff */
	struct {
		/** @reclaim.shrinker: Shrinker instance */
		struct shrinker *shrinker;

		/** @reclaim.lock: Lock protecting all LRUs */
		struct mutex lock;

		/**
		 * @reclaim.unused: BOs with unused pages
		 *
		 * Basically all buffers that got mmapped, vmapped or GPU mapped and
		 * then unmapped. There should be no contention on these buffers,
		 * making them ideal to reclaim.
		 */
		struct drm_gem_lru unused;

		/**
		 * @reclaim.mmapped: mmap()-ed buffers
		 *
		 * Those are relatively easy to reclaim since we don't need user
		 * agreement, we can simply teardown the mapping and let it fault on
		 * the next access.
		 */
		struct drm_gem_lru mmapped;

		/**
		 * @reclaim.gpu_mapped_shared: shared BO LRU list
		 *
		 * That's the most tricky BO type to reclaim, because it involves
		 * tearing down all mappings in all VMs where this BO is mapped,
		 * which increases the risk of contention and thus decreases the
		 * likeliness of success.
		 */
		struct drm_gem_lru gpu_mapped_shared;

		/**
		 * @reclaim.vms: VM LRU list
		 *
		 * VMs that have reclaimable BOs only mapped to a single VM are placed
		 * in this LRU. Reclaiming such BOs implies waiting for VM idleness
		 * (no in-flight GPU jobs targeting this VM), meaning we can't reclaim
		 * those if we're in a context where we can't block/sleep.
		 */
		struct list_head vms;

		/**
		 * @reclaim.gpu_mapped_count: Global counter of pages that are GPU mapped
		 *
		 * Allows us to get the number of reclaimable pages without walking
		 * the vms and gpu_mapped_shared LRUs.
		 */
		long gpu_mapped_count;

		/**
		 * @reclaim.retry_count: Number of times we ran the shrinker without being
		 * able to reclaim stuff
		 *
		 * Used to stop scanning GEMs when too many attempts were made
		 * without progress.
		 */
		atomic_t retry_count;

#ifdef CONFIG_DEBUG_FS
		/**
		 * @reclaim.nr_pages_reclaimed_on_last_scan: Number of pages reclaimed on the last
		 * shrinker scan
		 */
		unsigned long nr_pages_reclaimed_on_last_scan;
#endif
	} reclaim;

	/** @perf: Performance counter management data. */
	struct panthor_perf *perf;

	/** @unplug: Device unplug related fields. */
	struct {
		/** @unplug.lock: Lock used to serialize unplug operations. */
		struct mutex lock;

		/**
		 * @unplug.done: Completion object signaled when the unplug
		 * operation is done.
		 */
		struct completion done;
	} unplug;

	/** @reset: Reset related fields. */
	struct {
		/** @reset.wq: Ordered workqueue used to schedule reset operations. */
		struct workqueue_struct *wq;

		/** @reset.work: Reset work. */
		struct work_struct work;

		/** @reset.pending: Set to true if a reset is pending. */
		atomic_t pending;

		/** @reset.info: Information about origin/reason of reset. */
		struct panthor_reset_info info;

		/** @reset.info_lock: Lock protecting @reset.info. */
		spinlock_t info_lock;
	} reset;

	/** @pm: Power management related data. */
	struct {
		/** @pm.state_lock: Lock protecting PM states. */
		struct mutex state_lock;

		/** @pm.state: Power state. */
		atomic_t state;

		/** @pm.target: Target power state. */
		atomic_t target;

		/** @pm.is_system_suspending: Flag to indicate if system suspend
		 * is happening.
		 */
		bool is_system_suspending;

		/** @pm.no_resume: Prevents PM resume from occurring when != 0 */
		atomic_t no_resume;

		/**
		 * @pm.mmio_lock: Lock protecting MMIO userspace CPU mappings.
		 *
		 * This is needed to ensure we map the dummy IO pages when
		 * the device is being suspended, and the real IO pages when
		 * the device is being resumed. We can't just do with the
		 * state atomicity to deal with this race.
		 */
		struct mutex mmio_lock;

		/**
		 * @pm.dummy_latest_flush: Dummy LATEST_FLUSH page.
		 *
		 * Used to replace the real LATEST_FLUSH page when the GPU
		 * is suspended.
		 */
		struct page *dummy_latest_flush;

		/**
		 * @pm.mmio_access_allowed: Flag to indicate if HW access is allowed
		 *
		 * This is needed to ensure that a dummy page gets mapped for
		 * MMIO userspace CPU mappings when device is suspended and
		 * real register page gets mapped when the device is resumed.
		 */
		bool mmio_access_allowed;

		/**
		 * @pm.clocks_on: Flag to indicate if GPU clocks are enabled
		 *
		 * It is safe to access GPU registers as long as this flag is set.
		 * GPU cache maintenance operations can be safely skipped if
		 * the flag is not set.
		 */
		bool clocks_on;

		/** @pm.recovery_needed: True when a resume attempt failed. */
		atomic_t recovery_needed;
	} pm;

	/** @profile_mask: User-set profiling flags for job accounting. */
	u32 profile_mask;

	/** @current_frequency: Device clock frequency at present. Set by DVFS*/
	unsigned long current_frequency;

	/** @fast_rate: Maximum device clock frequency. Set by DVFS */
	unsigned long fast_rate;

	/** @dummy_doorbell_page: dummy doorbell page when queue is not on HW */
	struct page *dummy_doorbell_page;

	/** @protm: Protected mode related data. */
	struct {
		/** @protm.heap: Pointer to the protected heap */
		struct dma_heap *heap;

		/** @protm.sync_lock: RW lock for protm syncing */
		struct rw_semaphore sync_lock;
	} protm;

	/** @device_list: Global device list entry. */
	struct list_head device_list;

	/** @fw_trace: Firmware trace related data. */
	struct {
		/** @fw_trace.task: Task struct for firmware trace handling. */
		struct task_struct *task;

		/** @fw_trace.mask_lock: RW lock for protecting the trace mask */
		struct rw_semaphore mask_lock;

		/** @fw_trace.mask: The user-requested trace mask */
		u32 mask;
	} fw_trace;

	/** @gpu_metrics: GPU metrics state. */
	struct panthor_gpu_metrics *gpu_metrics;

	/** @gpu_to_cpu_time: Time conversion factors. */
	struct gpu_to_cpu_time {
		u64 multiplier;
		u64 divisor;
	} gpu_to_cpu_time;

	/** @always_on: true if always_on is selected. */
	bool always_on;

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
	/** @test: pointer to current Kunit test */
	struct kunit *test;
#endif

	/** @heap_purge_enabled: true if heap purge is enabled. */
	bool heap_purge_enabled;

	/** @printer: DRM printer. */
	struct drm_printer printer;

	/** @printer_lock: Lock to synchronize access to the DRM printer. */
	struct mutex printer_lock;

#ifdef CONFIG_DEBUG_FS
	/** @gems: Device-wide list of GEM objects owned by at least one file. */
	struct {
		/** @gems.lock: Protects the device-wide list of GEM objects. */
		struct mutex lock;

		/** @gems.node: Used to keep track of all the device's DRM objects */
		struct list_head node;
	} gems;
#endif
	/** @page_fault_count: Host/FW shared page-fault counter state. */
	struct {
		/**
		 * @page_fault_count.ptr_addr: GPU VA of the location in FW data memory
		 *
		 * It is extracted from the FW image header and will store
		 * the GPU VA of FW visible memory location where
		 * the @page_fault_count.count value will be written to.
		 */
		u32 ptr_addr;

		/**
		 * @page_fault_count.cpu_va: CPU VA of the FW visible memory location
		 *
		 * CPU VA address where the @page_fault_count.count value
		 * will be written to.
		 */
		u32 *cpu_va;

		/**
		 * @page_fault_count.count: the page fault counter
		 *
		 * It is incremented on every GPU page fault, just before the
		 * MMU is unblocked, to retry the memory transaction that caused the GPU
		 * page fault.
		 */
		u32 count;
	} page_fault_count;

	/** @phys_mem_total_lock: Serializes phys_mem_total modification and tracepoint emission. */
	spinlock_t phys_mem_total_lock;
	/** @phys_mem_total: Total amount of physical memory allocated for this device. */
	int64_t phys_mem_total;

	/** @pwr_control_delegated: true if power control is delegated to FW */
	bool pwr_control_delegated;

	/** @policy_groups: Pointer to an array of panthor_policy_group objects */
	struct panthor_policy_group *policy_groups;

	/** @policy_groups_count: Number of objects in the @policy_groups array */
	u32 policy_groups_count;

	/** @policy_group_valid_bits: Bitmask containing all valid policy group bits */
	u64 policy_group_valid_bits;

	/** @sysc_alloc: Encoded DT-provided SYSC_ALLOC overrides. */
	struct panthor_sysc_alloc sysc_alloc;
};

struct panthor_gpu_usage {
	u64 time;
	u64 cycles;
};

/**
 * struct panthor_file - Panthor file
 */
struct panthor_file {
	/** @ptdev: Device attached to this file. */
	struct panthor_device *ptdev;

	/** @drm_file: Corresponding drm_file */
	struct drm_file *drm_file;

	/**
	 * @process_name: Group leader name of the process that opened the file.
	 */
	char process_name[TASK_COMM_LEN];

	/** @user_mmio: User MMIO related fields. */
	struct {
		/**
		 * @user_mmio.offset: Offset used for user MMIO mappings.
		 *
		 * This offset should not be used to check the type of mapping
		 * except in panthor_mmap(). After that point, MMIO mapping
		 * offsets have been adjusted to match
		 * DRM_PANTHOR_USER_MMIO_OFFSET and that macro should be used
		 * instead.
		 * Make sure this rule is followed at all times, because
		 * userspace is in control of the offset, and can change the
		 * value behind our back. Otherwise it can lead to erroneous
		 * branching happening in kernel space.
		 */
		u64 offset;
	} user_mmio;

	/** @vms: VM pool attached to this file. */
	struct panthor_vm_pool *vms;

	/** @groups: Scheduling group pool attached to this file. */
	struct panthor_group_pool *groups;

	/** @xgs_queues: XGS queues attached to this file. */
	struct panthor_xgs_queue_pool *xgs_queues;

	/** @vm_create_lock: Lock used to serialize creation of VMs. */
	struct mutex vm_create_lock;

	/**
	 * @user_va_range: GPU virtual address range used for Userspace created
	 *                 buffer objects.
	 */
	u64 user_va_range;

	/** @aid: Application ID used for power/gpu_work_period tracepoint. */
	u32 aid;

	/** @stats: cycle and timestamp measures for job execution. */
	struct panthor_gpu_usage stats;

	/** @mem_total_lock: Serializes mem_total modifications and tracepoint emission. */
	spinlock_t mem_total_lock;

	/** @mem_total: Total amount of memory attached to this file. */
	int64_t mem_total;
};

/**
 * struct panthor_fence_cb - Panthor fence callback object used to relate fence signalling
 *			     callback to their respective jobs.
 */
struct panthor_fence_cb {
	/**
	 * @cb: Dma fence callback object used to keep track of registered
	 *      callbacks and is passed into callback.
	 */
	struct dma_fence_cb cb;

	/**
	 * @job: Base of the Panthor specific job types to be notified of
	 *       dependency signal.
	 */
	struct drm_sched_job *job;
};

static inline struct panthor_fence_cb *
panthor_fence_cb_create(void)
{
	return kzalloc(sizeof(struct panthor_fence_cb), GFP_KERNEL);
}

static inline void panthor_fence_cb_destroy(struct panthor_fence_cb *cb)
{
	kfree(cb);
}

u64 panthor_file_get_id(struct panthor_file *file);

int panthor_device_init(struct panthor_device *ptdev);
void panthor_device_unplug(struct panthor_device *ptdev);
void panthor_device_post_init(struct panthor_device *ptdev);

bool panthor_device_mem_policy_groups_lookup(struct panthor_device *ptdev, u8 group_id,
					     u64 *group_bits);

/**
 * panthor_device_schedule_reset_with_reason() - Schedules a reset operation
 * @ptdev: Panthor device.
 * @reason: Who and why triggered reset.
 */
void panthor_device_schedule_reset_with_reason(struct panthor_device *ptdev,
	struct panthor_reset_info *reason);

void _panthor_device_schedule_reset(struct panthor_device *ptdev,
	const char *file, int line, const char *func);

/**
 * panthor_device_schedule_reset() - Schedules a reset operation
 * @ptdev: Panthor device.
 */
#define panthor_device_schedule_reset(ptdev) \
	_panthor_device_schedule_reset(ptdev, __FILE__, __LINE__, __func__)

/**
 * panthor_device_reset_is_pending() - Checks if a reset is pending.
 * @ptdev: Panthor device.
 *
 * Return: true if a reset is pending, false otherwise.
 */
static inline bool panthor_device_reset_is_pending(struct panthor_device *ptdev)
{
	return atomic_read(&ptdev->reset.pending) != 0;
}

int panthor_device_mmap_io(struct panthor_file *pfile,
			   struct vm_area_struct *vma);

int panthor_device_resume(struct device *dev);
int panthor_device_suspend(struct device *dev);
int panthor_device_runtime_suspend(struct device *dev);
int panthor_device_runtime_resume(struct device *dev);
int panthor_device_prepare(struct device *dev);
void panthor_device_complete(struct device *dev);
int panthor_device_runtime_idle(struct device *dev);
void panthor_device_print(struct panthor_device *ptdev, const char *fmt, ...)
	__printf(2, 0);

int panthor_pm_mark_no_resume_start(struct panthor_device *ptdev);
void panthor_pm_mark_no_resume_end(struct panthor_device *ptdev);
DEFINE_GUARD(pm_no_resume, struct panthor_device *,
	     panthor_pm_mark_no_resume_start(_T),
	     panthor_pm_mark_no_resume_end(_T))

int panthor_pm_runtime_resume_and_get(struct panthor_device *ptdev);
static inline int panthor_device_resume_and_get(struct panthor_device *ptdev)
{
	int ret = panthor_pm_runtime_resume_and_get(ptdev);

	if (ret == -EAGAIN)
		return ret;

	/* If the resume failed, we need to clear the runtime_error, which
	 * can done by forcing the RPM state to suspended. If multiple
	 * threads called panthor_device_resume_and_get(), we only want
	 * one of them to update the state, hence the cmpxchg. Note that a
	 * thread might enter panthor_device_resume_and_get() and call
	 * pm_runtime_resume_and_get() after another thread had attempted
	 * to resume and failed. This means we will end up with an error
	 * without even attempting a resume ourselves. The only risk here
	 * is to report an error when the second resume attempt might have
	 * succeeded. Given resume errors are not expected, this is probably
	 * something we can live with.
	 */
	if (ret && atomic_cmpxchg(&ptdev->pm.recovery_needed, 1, 0) == 1)
		pm_runtime_set_suspended(ptdev->base.dev);

	return ret;
}

enum drm_panthor_exception_type {
	DRM_PANTHOR_EXCEPTION_OK = 0x00,
	DRM_PANTHOR_EXCEPTION_TERMINATED = 0x04,
	DRM_PANTHOR_EXCEPTION_KABOOM = 0x05,
	DRM_PANTHOR_EXCEPTION_EUREKA = 0x06,
	DRM_PANTHOR_EXCEPTION_ACTIVE = 0x08,
	DRM_PANTHOR_EXCEPTION_CS_RESOURCE_TERMINATED = 0x0f,
	DRM_PANTHOR_EXCEPTION_MAX_NON_FAULT = 0x3f,
	DRM_PANTHOR_EXCEPTION_CS_CONFIG_FAULT = 0x40,
	DRM_PANTHOR_EXCEPTION_CS_UNRECOVERABLE = 0x41,
	DRM_PANTHOR_EXCEPTION_CS_ENDPOINT_FAULT = 0x44,
	DRM_PANTHOR_EXCEPTION_CS_BUS_FAULT = 0x48,
	DRM_PANTHOR_EXCEPTION_CS_INVALID_INSTRUCTION = 0x49,
	DRM_PANTHOR_EXCEPTION_CS_CALL_STACK_OVERFLOW = 0x4a,
	DRM_PANTHOR_EXCEPTION_CS_INHERIT_FAULT = 0x4b,
	DRM_PANTHOR_EXCEPTION_CS_INVALID_SYNC = 0x4c,
	DRM_PANTHOR_EXCEPTION_INSTR_INVALID_PC = 0x50,
	DRM_PANTHOR_EXCEPTION_INSTR_INVALID_ENC = 0x51,
	DRM_PANTHOR_EXCEPTION_INSTR_BARRIER_FAULT = 0x55,
	DRM_PANTHOR_EXCEPTION_RT_STACK_OVERFLOW = 0x56, /* ARCH 15.x+ */
	DRM_PANTHOR_EXCEPTION_DATA_INVALID_FAULT = 0x58,
	DRM_PANTHOR_EXCEPTION_TILE_RANGE_FAULT = 0x59,
	DRM_PANTHOR_EXCEPTION_ADDR_RANGE_FAULT = 0x5a,
	DRM_PANTHOR_EXCEPTION_IMPRECISE_FAULT = 0x5b,
	DRM_PANTHOR_EXCEPTION_OUT_OF_MEMORY = 0x60,
	DRM_PANTHOR_EXCEPTION_NX_DATA_INVALID_FAULT = 0x61, /* ARCH 15.x+ */
	DRM_PANTHOR_EXCEPTION_NX_ADDR_RANGE_FAULT = 0x62, /* ARCH 15.x+ */
	DRM_PANTHOR_EXCEPTION_NX_TSU_SPACE_FAULT = 0x63, /* ARCH 15.x+ */
	DRM_PANTHOR_EXCEPTION_NX_TSU_INVALID_ENC = 0x64, /* ARCH 15.x+ */
	DRM_PANTHOR_EXCEPTION_NX_WEIGHT_STREAM_ERROR = 0x65, /* ARCH 15.x+ */
	DRM_PANTHOR_EXCEPTION_FIRMWARE_INTERNAL_ERROR = 0x68, /* pre-ARCH 15.x */
	DRM_PANTHOR_EXCEPTION_RESOURCE_EVICTION_TIMEOUT = 0x69,
	DRM_PANTHOR_EXCEPTION_GPU_BUS_FAULT = 0x80,
	DRM_PANTHOR_EXCEPTION_GPU_SHAREABILITY_FAULT = 0x88,
	DRM_PANTHOR_EXCEPTION_SYSTEM_SHAREABILITY_FAULT = 0x89, /* pre-ARCH 15.x */
	DRM_PANTHOR_EXCEPTION_GPU_CACHEABILITY_FAULT = 0x8a,
	DRM_PANTHOR_EXCEPTION_TRANSLATION_FAULT_0 = 0xc0,
	DRM_PANTHOR_EXCEPTION_TRANSLATION_FAULT_1 = 0xc1,
	DRM_PANTHOR_EXCEPTION_TRANSLATION_FAULT_2 = 0xc2,
	DRM_PANTHOR_EXCEPTION_TRANSLATION_FAULT_3 = 0xc3,
	DRM_PANTHOR_EXCEPTION_TRANSLATION_FAULT_4 = 0xc4,
	DRM_PANTHOR_EXCEPTION_PERMISSION_FAULT_0 = 0xc8,
	DRM_PANTHOR_EXCEPTION_PERMISSION_FAULT_1 = 0xc9,
	DRM_PANTHOR_EXCEPTION_PERMISSION_FAULT_2 = 0xca,
	DRM_PANTHOR_EXCEPTION_PERMISSION_FAULT_3 = 0xcb,
	DRM_PANTHOR_EXCEPTION_ACCESS_FLAG_1 = 0xd9,
	DRM_PANTHOR_EXCEPTION_ACCESS_FLAG_2 = 0xda,
	DRM_PANTHOR_EXCEPTION_ACCESS_FLAG_3 = 0xdb,
	DRM_PANTHOR_EXCEPTION_ADDRESS_SIZE_FAULT_IN = 0xe0,
	DRM_PANTHOR_EXCEPTION_ADDRESS_SIZE_FAULT_OUT0 = 0xe4,
	DRM_PANTHOR_EXCEPTION_ADDRESS_SIZE_FAULT_OUT1 = 0xe5,
	DRM_PANTHOR_EXCEPTION_ADDRESS_SIZE_FAULT_OUT2 = 0xe6,
	DRM_PANTHOR_EXCEPTION_ADDRESS_SIZE_FAULT_OUT3 = 0xe7,
	DRM_PANTHOR_EXCEPTION_MEMORY_ATTRIBUTE_FAULT_0 = 0xe8,
	DRM_PANTHOR_EXCEPTION_MEMORY_ATTRIBUTE_FAULT_1 = 0xe9,
	DRM_PANTHOR_EXCEPTION_MEMORY_ATTRIBUTE_FAULT_2 = 0xea,
	DRM_PANTHOR_EXCEPTION_MEMORY_ATTRIBUTE_FAULT_3 = 0xeb,
};

/**
 * panthor_exception_is_fault() - Checks if an exception is a fault.
 * @exception_code: Exception code taken from enum drm_panthor_extension_type.
 *
 * Return: true if the exception is a fault, false otherwise.
 */
static inline bool
panthor_exception_is_fault(u32 exception_code)
{
	return exception_code > DRM_PANTHOR_EXCEPTION_MAX_NON_FAULT;
}

const char *panthor_exception_name(struct panthor_device *ptdev,
				   u32 exception_code);

const char *panthor_access_type_name(struct panthor_device *ptdev,
				     u32 fault_status);

/**
 * PANTHOR_IRQ_HANDLER() - Define interrupt handlers and the interrupt
 * registration function.
 * @__name: Name for the new interrupt handler.
 * @__reg_prefix: Fragment to find the base address for the register mapping.
 * @__handler: Handler to call as part of the threaded IRQ handling.
 *
 * The boiler-plate to gracefully deal with shared interrupts is
 * auto-generated. All you have to do is call PANTHOR_IRQ_HANDLER()
 * just after the actual handler. The handler prototype is:
 *
 * void (*handler)(struct panthor_device *, u32 status);
 */
#define PANTHOR_IRQ_HANDLER(__name, __reg_prefix, __handler)					\
static irqreturn_t panthor_ ## __name ## _irq_raw_handler(int irq, void *data)			\
{												\
	struct panthor_irq *pirq = data;							\
	struct panthor_device *ptdev = pirq->ptdev;						\
	const u64 base = ptdev->hw->map.__name ## _irq.base;					\
	enum panthor_irq_state old_state;							\
												\
	guard(spinlock_irqsave)(&pirq->mask_lock);						\
	if (atomic_read(&pirq->state) == PANTHOR_IRQ_STATE_SUSPENDED)				\
		return IRQ_NONE;								\
	if (!panthor_has_gpu_access(ptdev))							\
		return IRQ_NONE;								\
	if (!gpu_read(ptdev, base + __reg_prefix ## _INT_STAT))					\
		return IRQ_NONE;								\
												\
	old_state = atomic_cmpxchg(&pirq->state,						\
				   PANTHOR_IRQ_STATE_ACTIVE,					\
				   PANTHOR_IRQ_STATE_PROCESSING);				\
	if (old_state != PANTHOR_IRQ_STATE_ACTIVE)						\
		return IRQ_NONE;								\
												\
	gpu_write(ptdev, base + __reg_prefix ## _INT_MASK, 0);					\
	return IRQ_WAKE_THREAD;									\
}												\
												\
static irqreturn_t panthor_ ## __name ## _irq_threaded_handler(int irq, void *data)		\
{												\
	struct panthor_irq *pirq = data;							\
	struct panthor_device *ptdev = pirq->ptdev;						\
	const u64 base = ptdev->hw->map.__name ## _irq.base;					\
	irqreturn_t ret = IRQ_NONE;								\
												\
	while (true) {										\
		u32 status = gpu_read(ptdev, base + __reg_prefix ## _INT_RAWSTAT) & pirq->mask;	\
												\
		if (!status)									\
			break;									\
												\
		__handler(ptdev, status);							\
		ret = IRQ_HANDLED;								\
	}											\
												\
	scoped_guard(spinlock_irqsave, &pirq->mask_lock) {					\
		enum panthor_irq_state old_state;						\
												\
		old_state = atomic_cmpxchg(&pirq->state,					\
					PANTHOR_IRQ_STATE_PROCESSING,				\
					PANTHOR_IRQ_STATE_ACTIVE);				\
		if (old_state == PANTHOR_IRQ_STATE_PROCESSING)					\
			gpu_write(ptdev, base + __reg_prefix ## _INT_MASK, pirq->mask);		\
	}											\
												\
	return ret;										\
}												\
												\
static inline void panthor_ ## __name ## _irq_suspend(struct panthor_irq *pirq)			\
{												\
	struct panthor_device *ptdev = pirq->ptdev;						\
	const u64 base = ptdev->hw->map.__name ## _irq.base;					\
												\
	scoped_guard(spinlock_irqsave, &pirq->mask_lock) {					\
		atomic_set(&pirq->state, PANTHOR_IRQ_STATE_SUSPENDING);				\
		if (panthor_has_gpu_access(ptdev))						\
			gpu_write(pirq->ptdev, base + __reg_prefix ## _INT_MASK, 0);		\
	}											\
	synchronize_irq(pirq->irq);								\
	scoped_guard(spinlock_irqsave, &pirq->mask_lock)					\
		atomic_set(&pirq->state, PANTHOR_IRQ_STATE_SUSPENDED);				\
}												\
												\
static inline void panthor_ ## __name ## _irq_resume(struct panthor_irq *pirq)			\
{												\
	struct panthor_device *ptdev = pirq->ptdev;						\
	const u64 base = ptdev->hw->map.__name ## _irq.base;					\
												\
	guard(spinlock_irqsave)(&pirq->mask_lock);						\
												\
	atomic_set(&pirq->state, PANTHOR_IRQ_STATE_ACTIVE);					\
	gpu_write(pirq->ptdev, base + __reg_prefix ## _INT_CLEAR, pirq->mask);			\
	gpu_write(pirq->ptdev, base + __reg_prefix ## _INT_MASK, pirq->mask);			\
}												\
												\
static int panthor_request_ ## __name ## _irq(struct panthor_device *ptdev,			\
					      struct panthor_irq *pirq,				\
					      int irq, u32 mask)				\
{												\
	pirq->ptdev = ptdev;									\
	pirq->irq = irq;									\
	pirq->mask = mask;									\
	spin_lock_init(&pirq->mask_lock);							\
	panthor_ ## __name ## _irq_resume(pirq);						\
												\
	return devm_request_threaded_irq(ptdev->base.dev, irq,					\
					 panthor_ ## __name ## _irq_raw_handler,		\
					 panthor_ ## __name ## _irq_threaded_handler,		\
					 IRQF_SHARED, KBUILD_MODNAME "-" # __name,		\
					 pirq);							\
}												\
												\
static inline void panthor_ ## __name ## _irq_enable_events(struct panthor_irq *pirq, u32 mask)	\
{												\
	struct panthor_device *ptdev = pirq->ptdev;						\
	const u64 base = ptdev->hw->map.__name ## _irq.base;					\
												\
	guard(spinlock_irqsave)(&pirq->mask_lock);						\
	pirq->mask |= mask;									\
												\
	if (atomic_read(&pirq->state) == PANTHOR_IRQ_STATE_ACTIVE)				\
		gpu_write(pirq->ptdev, base + __reg_prefix ## _INT_MASK, pirq->mask);		\
}												\
												\
static inline void panthor_ ## __name ## _irq_disable_events(struct panthor_irq *pirq, u32 mask)\
{												\
	struct panthor_device *ptdev = pirq->ptdev;						\
	const u64 base = ptdev->hw->map.__name ## _irq.base;					\
												\
	guard(spinlock_irqsave)(&pirq->mask_lock);						\
	pirq->mask &= ~mask;									\
												\
	if (atomic_read(&pirq->state) == PANTHOR_IRQ_STATE_ACTIVE)				\
		gpu_write(pirq->ptdev, base + __reg_prefix ## _INT_MASK, pirq->mask);		\
}

/*
 * We currently set the maximum of groups per file to an arbitrary low value.
 * But this can be updated if we need more.
 */
#define MAX_GROUPS_PER_POOL 128

/*
 * The maximum page size supported by the driver, when running with a smaller
 * page size only the first page at this offset is valid.
 */
#define DRM_PANTHOR_MAX_PAGE_SHIFT		16

/* Carve out private MMIO offsets */
#define PANTHOR_PRIVATE_MMIO_OFFSET  (DRM_PANTHOR_USER_MMIO_OFFSET + (1ull << 42))

/*
 * Give out file offset for doorbell pages based on the group ID allocated from
 * the per-file group pool. Pass gid - 1, because group IDs start at 1.
 */
#define PANTHOR_DOORBELL_OFFSET(gid_idx) (PANTHOR_PRIVATE_MMIO_OFFSET + \
					  ((gid_idx) << DRM_PANTHOR_MAX_PAGE_SHIFT))
#define PANTHOR_DOORBELL_OFFSET_START PANTHOR_DOORBELL_OFFSET(0)
#define PANTHOR_DOORBELL_OFFSET_END PANTHOR_DOORBELL_OFFSET(MAX_GROUPS_PER_POOL)
#define PANTHOR_DOORBELL_GROUP_FROM_OFFSET(offset) \
	((offset - PANTHOR_PRIVATE_MMIO_OFFSET) >> DRM_PANTHOR_MAX_PAGE_SHIFT)

/*
 * Give out file offset for CSG User IO pages based on the group ID allocated
 * from the per-file group pool. Pass gid - 1, because group IDs start at 1.
 */
#define PANTHOR_USER_IO_OFFSET(gid_idx) (PANTHOR_DOORBELL_OFFSET_END + \
		((gid_idx) << DRM_PANTHOR_MAX_PAGE_SHIFT))
#define PANTHOR_USER_IO_OFFSET_START PANTHOR_USER_IO_OFFSET(0)
#define PANTHOR_USER_IO_OFFSET_END PANTHOR_USER_IO_OFFSET(MAX_GROUPS_PER_POOL)
#define PANTHOR_USER_IO_GROUP_FROM_OFFSET(offset) \
	((offset - PANTHOR_USER_IO_OFFSET_START) >> DRM_PANTHOR_MAX_PAGE_SHIFT)

extern struct workqueue_struct *panthor_cleanup_wq;


bool panthor_has_gpu_access(struct panthor_device *ptdev);

bool panthor_has_gpu_reg_access(struct panthor_device *ptdev, u32 reg);

void gpu_write(struct panthor_device *ptdev, u32 reg, u32 data);

static inline u32 gpu_read(struct panthor_device *ptdev, u32 reg)
{
	if (!panthor_has_gpu_reg_access(ptdev, reg))
		return 0;

	return readl(ptdev->iomem + reg);
}

static inline u32 gpu_read_relaxed(struct panthor_device *ptdev, u32 reg)
{
	if (!panthor_has_gpu_reg_access(ptdev, reg))
		return 0;

	return readl_relaxed(ptdev->iomem + reg);
}

static inline void gpu_write64(struct panthor_device *ptdev, u32 reg, u64 data)
{
	gpu_write(ptdev, reg, lower_32_bits(data));
	gpu_write(ptdev, reg + 4, upper_32_bits(data));
}

static inline u64 gpu_read64(struct panthor_device *ptdev, u32 reg)
{
	return (gpu_read(ptdev, reg) | ((u64)gpu_read(ptdev, reg + 4) << 32));
}

static inline u64 gpu_read64_relaxed(struct panthor_device *ptdev, u32 reg)
{
	return (gpu_read_relaxed(ptdev, reg) |
		((u64)gpu_read_relaxed(ptdev, reg + 4) << 32));
}

static inline u64 gpu_read64_counter(struct panthor_device *ptdev, u32 reg)
{
	u32 lo, hi1, hi2;

	do {
		hi1 = gpu_read(ptdev, reg + 4);
		lo = gpu_read(ptdev, reg);
		hi2 = gpu_read(ptdev, reg + 4);
	} while (hi1 != hi2);

	return lo | ((u64)hi2 << 32);
}

#define gpu_read_poll_timeout(dev, reg, val, cond, delay_us, timeout_us)	\
	read_poll_timeout(gpu_read, val, cond, delay_us, timeout_us, false,	\
			  dev, reg)

#define gpu_read_poll_timeout_atomic(dev, reg, val, cond, delay_us,		\
				     timeout_us)				\
	read_poll_timeout_atomic(gpu_read, val, cond, delay_us, timeout_us,	\
				 false, dev, reg)

#define gpu_read64_poll_timeout(dev, reg, val, cond, delay_us, timeout_us)	\
	read_poll_timeout(gpu_read64, val, cond, delay_us, timeout_us, false,	\
			  dev, reg)

#define gpu_read64_poll_timeout_atomic(dev, reg, val, cond, delay_us,		\
				       timeout_us)				\
	read_poll_timeout_atomic(gpu_read64, val, cond, delay_us, timeout_us,	\
				 false, dev, reg)

#define gpu_read_relaxed_poll_timeout_atomic(dev, reg, val, cond, delay_us,	\
					     timeout_us)			\
	read_poll_timeout_atomic(gpu_read_relaxed, val, cond, delay_us,		\
				 timeout_us, false, dev, reg)

#define gpu_read64_relaxed_poll_timeout(dev, reg, val, cond, delay_us,		\
					timeout_us)				\
	read_poll_timeout(gpu_read64_relaxed, val, cond, delay_us, timeout_us,	\
			  false, dev, reg)

static inline u64 panthor_gpu_to_cpu_time(struct panthor_device *ptdev, u64 gpu_time)
{
	const struct gpu_to_cpu_time *t = &ptdev->gpu_to_cpu_time;

	return mul_u64_u64_div_u64(gpu_time, t->multiplier, t->divisor);
}

static inline u64 panthor_cpu_to_gpu_time(struct panthor_device *ptdev, u64 cpu_time)
{
	const struct gpu_to_cpu_time *t = &ptdev->gpu_to_cpu_time;

	return mul_u64_u64_div_u64(cpu_time, t->divisor, t->multiplier);
}

void panthor_device_fault_source_show_10(struct panthor_device *ptdev,
					 u32 source_id,
					 u32 access_type);
void panthor_device_fault_source_show_14(struct panthor_device *ptdev,
					 u32 source_id,
					 u32 access_type);

static inline struct panthor_device *to_panthor_device(struct drm_device *ddev)
{
	return container_of(ddev, struct panthor_device, base);
}

#endif
