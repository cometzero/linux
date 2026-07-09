// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2018 Marty E. Plummer <hanetzer@startmail.com> */
/* Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org> */
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <kunit/static_stub.h>
#include "linux/cleanup.h"
#include <linux/clk.h>
#include <linux/dma-heap.h>
#include <linux/gcd.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/reset.h>
#include <linux/time64.h>
#include <linux/units.h>

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>

#include "panthor_aw.h"
#include "panthor_devfreq.h"
#include "panthor_device.h"
#include "panthor_devcoredump.h"
#include "panthor_fw.h"
#include "panthor_gem.h"
#include "panthor_gpu.h"
#include "panthor_gpu_metrics.h"
#include "panthor_hw.h"
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
#include "panthor_heap.h"
#endif
#include "panthor_mmu.h"
#include "panthor_perf.h"
#include "panthor_props.h"
#include "panthor_pwr.h"
#include "panthor_regs.h"
#include "panthor_sched.h"
#include "panthor_trace.h"
#include "panthor_trace_power.h"

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/panthor_kunit_helpers.h"
#endif

#define CLK_NAME_CORE "core"
#define CLK_NAME_COREGROUP "coregroup"
#define CLK_NAME_STACKS "stacks"
#define CLK_NAME_NEURAL "neural"

#define PANTHOR_PM_USAGE_COUNT_WAIT_DELAY_US (10U * USEC_PER_MSEC)
#define PANTHOR_PM_TRANSITION_WAIT_DELAY_US (10U * USEC_PER_MSEC)
#define PANTHOR_PM_ENABLE_WAIT_DELAY_US (10U * USEC_PER_MSEC)

#ifdef CONFIG_DRM_PANTHOR_PM_USAGE_COUNT_WAIT_TIMEOUT_US
#define PANTHOR_PM_USAGE_COUNT_WAIT_TIMEOUT_US CONFIG_DRM_PANTHOR_PM_USAGE_COUNT_WAIT_TIMEOUT_US
#else
#define PANTHOR_PM_USAGE_COUNT_WAIT_TIMEOUT_US (4500U * USEC_PER_MSEC)
#endif

#ifdef CONFIG_DRM_PANTHOR_PM_TRANSITION_WAIT_TIMEOUT_US
#define PANTHOR_PM_TRANSITION_WAIT_TIMEOUT_US CONFIG_DRM_PANTHOR_PM_TRANSITION_WAIT_TIMEOUT_US
#else
#define PANTHOR_PM_TRANSITION_WAIT_TIMEOUT_US (4500U * USEC_PER_MSEC)
#endif

#ifdef CONFIG_DRM_PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US
#define PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US CONFIG_DRM_PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US
#else
#define PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US (2U * GPU_REQUEST_TIMEOUT_MS * USEC_PER_MSEC)
#endif

#ifdef CONFIG_DRM_PANTHOR_AUTOSUSPEND_TIMEOUT_MS
#define PANTHOR_AUTOSUSPEND_TIMEOUT_MS CONFIG_DRM_PANTHOR_AUTOSUSPEND_TIMEOUT_MS
#else
#define PANTHOR_AUTOSUSPEND_TIMEOUT_MS 50
#endif

MODULE_PARM_DESC(protm_heap_name,
	"DMA heap name, from which to allocate protected buffers");
static char *protm_heap_name;
module_param(protm_heap_name, charp, 0444);

bool panthor_has_gpu_access(struct panthor_device *ptdev)
{
	/*
	 * This check covers the case when panthor_aw is not yet ready and for
	 * GPUs that do not have support for access windows.
	 */
	if (!ptdev->aw)
		return true;

	return !!(readl(ptdev->iomem + WINDOW_STATUS) & WINDOW_STATUS_WINDOW_OPEN);
}

bool panthor_has_gpu_reg_access(struct panthor_device *ptdev, u32 reg)
{
#if defined(CONFIG_DEBUG_KERNEL) && !IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
	/*
	 * Allow register access for registers in the WINDOW_CONTROL page as
	 * these should be always present. This should also be valid for devices
	 * without support for access windows as panthor_has_gpu_access() should
	 * always return true in those cases.
	 * This check also takes into account the case between the WINDOW_CLOSED state
	 * and the device entering a suspended state, when the driver should not issue
	 * warnings that the registers are not accessible while it is cleaning up its
	 * states.
	 */
	if (reg < WINDOW_CONTROL_SIZE)
		return true;

	if (drm_WARN(&ptdev->base,
		     (atomic_read(&ptdev->pm.state) == PANTHOR_DEVICE_PM_STATE_SUSPENDED) &&
		     (atomic_read(&ptdev->pm.target) == PANTHOR_DEVICE_PM_STATE_SUSPENDED),
		     "Invalid access from 0x%x", reg))
		return false;

	if (!panthor_has_gpu_access(ptdev))
		return false;
#endif
	return true;
}

static int panthor_clk_notifier_callback(struct notifier_block *nb,
					 unsigned long action,
					 void *data)
{
	struct panthor_clk_domain *clk_domain = container_of(nb,
							     struct panthor_clk_domain,
							     clk_nb);

	if (atomic_read(&clk_domain->ptdev->pm.state) != PANTHOR_DEVICE_PM_STATE_SUSPENDED)
		trace_gpu_frequency(clk_get_rate(clk_domain->clk) / HZ_PER_KHZ, clk_domain->id);

	return 0;
}

static int panthor_clk_init(struct panthor_device *ptdev)
{
	int ret = 0;

	ptdev->clks.core.clk = devm_clk_get(ptdev->base.dev, NULL);
	if (IS_ERR(ptdev->clks.core.clk))
		return dev_err_probe(ptdev->base.dev,
				     PTR_ERR(ptdev->clks.core.clk),
				     "get %s clock failed", CLK_NAME_CORE);

	if (ptdev->clks.core.clk) {
		drm_info(&ptdev->base,
			 "%s clock id %u rate = %lu\n",
			 CLK_NAME_CORE,
			 PANTHOR_CLOCKS_CORE_DOMAIN_ID,
			 clk_get_rate(ptdev->clks.core.clk));

		ptdev->clks.core.ptdev = ptdev;
		ptdev->clks.core.id = PANTHOR_CLOCKS_CORE_DOMAIN_ID;
		ptdev->clks.core.clk_nb.notifier_call = panthor_clk_notifier_callback;
		ret = devm_clk_notifier_register(ptdev->base.dev,
						 ptdev->clks.core.clk,
						 &ptdev->clks.core.clk_nb);
		if (ret)
			return ret;
	}

	ptdev->clks.coregroup.clk = devm_clk_get_optional(ptdev->base.dev, CLK_NAME_COREGROUP);
	if (IS_ERR(ptdev->clks.coregroup.clk))
		return dev_err_probe(ptdev->base.dev,
				     PTR_ERR(ptdev->clks.coregroup.clk),
				     "get %s clock failed", CLK_NAME_COREGROUP);

	if (ptdev->clks.coregroup.clk) {
		drm_info(&ptdev->base,
			 "%s clock id %u rate = %lu\n",
			 CLK_NAME_COREGROUP,
			 PANTHOR_CLOCKS_COREGROUP_DOMAIN_ID,
			 clk_get_rate(ptdev->clks.coregroup.clk));

		ptdev->clks.coregroup.ptdev = ptdev;
		ptdev->clks.coregroup.id = PANTHOR_CLOCKS_COREGROUP_DOMAIN_ID;
		ptdev->clks.coregroup.clk_nb.notifier_call = panthor_clk_notifier_callback;
		ret = devm_clk_notifier_register(ptdev->base.dev,
						 ptdev->clks.coregroup.clk,
						 &ptdev->clks.coregroup.clk_nb);
		if (ret)
			return ret;
	} else
		drm_info(&ptdev->base, "No %s clock in dts\n", CLK_NAME_COREGROUP);

	ptdev->clks.stacks.clk = devm_clk_get_optional(ptdev->base.dev, CLK_NAME_STACKS);
	if (IS_ERR(ptdev->clks.stacks.clk))
		return dev_err_probe(ptdev->base.dev,
				     PTR_ERR(ptdev->clks.stacks.clk),
				     "get %s clock failed", CLK_NAME_STACKS);

	if (ptdev->clks.stacks.clk) {
		drm_info(&ptdev->base,
			 "%s clock id %u rate = %lu\n",
			 CLK_NAME_STACKS,
			 PANTHOR_CLOCKS_STACKS_DOMAIN_ID,
			 clk_get_rate(ptdev->clks.stacks.clk));

		ptdev->clks.stacks.ptdev = ptdev;
		ptdev->clks.stacks.id = PANTHOR_CLOCKS_STACKS_DOMAIN_ID;
		ptdev->clks.stacks.clk_nb.notifier_call = panthor_clk_notifier_callback;
		ret = devm_clk_notifier_register(ptdev->base.dev,
						 ptdev->clks.stacks.clk,
						 &ptdev->clks.stacks.clk_nb);
		if (ret)
			return ret;
	} else
		drm_info(&ptdev->base, "No %s clock in dts\n", CLK_NAME_STACKS);

	ptdev->clks.neural.clk = devm_clk_get_optional(ptdev->base.dev, CLK_NAME_NEURAL);
	if (IS_ERR(ptdev->clks.neural.clk))
		return dev_err_probe(ptdev->base.dev,
				     PTR_ERR(ptdev->clks.neural.clk),
				     "get %s clock failed", CLK_NAME_NEURAL);

	if (ptdev->clks.neural.clk) {
		drm_info(&ptdev->base,
			 "%s clock id %u rate = %lu\n",
			 CLK_NAME_NEURAL,
			 PANTHOR_CLOCKS_NEURAL_DOMAIN_ID,
			 clk_get_rate(ptdev->clks.neural.clk));

		ptdev->clks.neural.ptdev = ptdev;
		ptdev->clks.neural.id = PANTHOR_CLOCKS_NEURAL_DOMAIN_ID;
		ptdev->clks.neural.clk_nb.notifier_call = panthor_clk_notifier_callback;
		ret = devm_clk_notifier_register(ptdev->base.dev,
						 ptdev->clks.neural.clk,
						 &ptdev->clks.neural.clk_nb);
		if (ret)
			return ret;
	} else
		drm_info(&ptdev->base, "No %s clock in dts\n", CLK_NAME_NEURAL);

	return ret;
}

static int panthor_clk_resume(struct panthor_device *ptdev)
{
	int ret = 0;

	ret = clk_prepare_enable(ptdev->clks.core.clk);
	if (ret)
		return ret;

	ret = clk_prepare_enable(ptdev->clks.stacks.clk);
	if (ret)
		goto err_disable_core_clk;

	ret = clk_prepare_enable(ptdev->clks.coregroup.clk);
	if (ret)
		goto err_disable_stacks_clk;

	ret = clk_prepare_enable(ptdev->clks.neural.clk);
	if (ret)
		goto err_disable_coregroup_clk;

	return 0;

err_disable_coregroup_clk:
	clk_disable_unprepare(ptdev->clks.coregroup.clk);

err_disable_stacks_clk:
	clk_disable_unprepare(ptdev->clks.stacks.clk);

err_disable_core_clk:
	clk_disable_unprepare(ptdev->clks.core.clk);

	return ret;
}

static void panthor_clk_suspend(struct panthor_device *ptdev)
{
	clk_disable_unprepare(ptdev->clks.neural.clk);
	clk_disable_unprepare(ptdev->clks.coregroup.clk);
	clk_disable_unprepare(ptdev->clks.stacks.clk);
	clk_disable_unprepare(ptdev->clks.core.clk);
}

void panthor_device_unplug(struct panthor_device *ptdev)
{
	panthor_reset_info_free_cb reset_free_cb = NULL;
	void *reset_data = NULL;

	/* This function can be called from two different path: the reset work
	 * and the platform device remove callback. drm_dev_unplug() doesn't
	 * deal with concurrent callers, so we have to protect drm_dev_unplug()
	 * calls with our own lock, and bail out if the device is already
	 * unplugged.
	 */
	mutex_lock(&ptdev->unplug.lock);
	if (drm_dev_is_unplugged(&ptdev->base)) {
		/* Someone beat us, release the lock and wait for the unplug
		 * operation to be reported as done.
		 **/
		mutex_unlock(&ptdev->unplug.lock);
		wait_for_completion(&ptdev->unplug.done);
		return;
	}

	drm_WARN_ON(&ptdev->base, pm_runtime_get_sync(ptdev->base.dev) < 0);

	/* Call drm_dev_unplug() so any access to HW blocks happening after
	 * that point get rejected.
	 */
	drm_dev_unplug(&ptdev->base);

	/* We do the rest of the unplug with the unplug lock released,
	 * future callers will wait on ptdev->unplug.done anyway.
	 */
	mutex_unlock(&ptdev->unplug.lock);

	drm_warn(&ptdev->base, "Device unplug with %d file users",
		 atomic_read(&ptdev->base.open_count));

	ptdev->inited = false;

	/* Now, try to cleanly shutdown the GPU before the device resources
	 * get reclaimed.
	 */
	panthor_gpu_metrics_unplug(ptdev);
	panthor_perf_unplug(ptdev);
	panthor_sched_unplug(ptdev);
	panthor_fw_unplug(ptdev);
	panthor_mmu_unplug(ptdev);
	panthor_gem_shrinker_unplug(ptdev);
	panthor_gpu_unplug(ptdev);
	panthor_pwr_unplug(ptdev);
	panthor_aw_unplug(ptdev);

	if (ptdev->protm.heap)
		dma_heap_put(ptdev->protm.heap);

	pm_runtime_dont_use_autosuspend(ptdev->base.dev);
	pm_runtime_put_sync_suspend(ptdev->base.dev);

	/* If PM is disabled, we need to call the suspend handler manually. */
	if (!IS_ENABLED(CONFIG_PM))
		panthor_device_suspend(ptdev->base.dev);

	pm_runtime_set_suspended(ptdev->base.dev);

	mutex_destroy(&ptdev->printer_lock);

	panthor_devfreq_term(ptdev);

	spin_lock(&ptdev->reset.info_lock);
	if (ptdev->reset.info.data && ptdev->reset.info.free) {
		reset_free_cb = ptdev->reset.info.free;
		reset_data = ptdev->reset.info.data;
	}
	_panthor_reset_info_init(&ptdev->reset.info, NULL, 0, NULL);
	spin_unlock(&ptdev->reset.info_lock);

	if (reset_data && reset_free_cb)
		reset_free_cb(reset_data);

	/* Report the unplug operation as done to unblock concurrent
	 * panthor_device_unplug() callers.
	 */
	complete_all(&ptdev->unplug.done);
}

static bool panthor_device_is_initialized(struct panthor_device *ptdev)
{
	return ptdev->inited;
}

static void panthor_device_reset_cleanup(struct drm_device *ddev, void *data)
{
	struct panthor_device *ptdev = to_panthor_device(ddev);

	cancel_work_sync(&ptdev->reset.work);
	destroy_workqueue(ptdev->reset.wq);
}

static void panthor_reset_set_reason(struct panthor_device *ptdev,
	struct panthor_reset_info *reason)
{
	panthor_reset_info_free_cb reset_free_cb = NULL;
	void *reset_data = NULL;

	spin_lock(&ptdev->reset.info_lock);

	if (ptdev->reset.info.data && ptdev->reset.info.free) {
		reset_free_cb = ptdev->reset.info.free;
		reset_data = ptdev->reset.info.data;
	}

	if (reason)
		memcpy(&ptdev->reset.info, reason, sizeof(*reason));
	else
		_panthor_reset_info_init(&ptdev->reset.info, NULL, 0, NULL);

	spin_unlock(&ptdev->reset.info_lock);

	if (reset_data && reset_free_cb)
		reset_free_cb(reset_data);
}

void panthor_device_schedule_reset_with_reason(struct panthor_device *ptdev,
	struct panthor_reset_info *reason)
{
	if (!atomic_cmpxchg(&ptdev->reset.pending, 0, 1) &&
	    atomic_read(&ptdev->pm.state) == PANTHOR_DEVICE_PM_STATE_ACTIVE) {
		panthor_reset_set_reason(ptdev, reason);
		queue_work(ptdev->reset.wq, &ptdev->reset.work);
	} else {
		if (reason && reason->data && reason->free)
			reason->free(reason->data);
	}
}

void _panthor_device_schedule_reset(struct panthor_device *ptdev,
	const char *file, int line, const char *func)
{
	struct panthor_reset_info reason;

	_panthor_reset_info_init(&reason, file, line, func);

	struct task_struct *task = current->group_leader;

	if (task) {
		reason.pid = task->pid;
		get_task_comm(reason.task_comm, task);
	}

	panthor_device_schedule_reset_with_reason(ptdev, &reason);
}

static void panthor_device_reset_work(struct work_struct *work)
{
	struct panthor_device *ptdev = container_of(work, struct panthor_device, reset.work);
	int ret = 0, cookie;

	trace_panthor_device_power_reset_guard(ptdev);

	/* If the device is entering suspend, we don't reset. A slow reset will
	 * be forced at resume time instead.
	 */
	if (atomic_read(&ptdev->pm.target) != PANTHOR_DEVICE_PM_STATE_ACTIVE)
		return;

	if (!panthor_device_is_initialized(ptdev))
		return;

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return;

	panthor_dev_coredump(ptdev);
	panthor_perf_pre_reset(ptdev);
	panthor_sched_pre_reset(ptdev);
	panthor_fw_pre_reset(ptdev, true);
	panthor_mmu_pre_reset(ptdev);

	ptdev->hw->ops.soft_reset(ptdev);

	if (!panthor_has_gpu_access(ptdev)) {
		/* Make sure reset is no longer pending */
		atomic_set(&ptdev->reset.pending, 0);
		drm_dev_exit(cookie);
		return;
	}

	panthor_hw_post_reset(ptdev);
	ptdev->hw->ops.l2_power_on(ptdev);
	panthor_update_timestamp_offset(ptdev);
	panthor_mmu_post_reset(ptdev);
	ret = panthor_fw_post_reset(ptdev);
	atomic_set(&ptdev->reset.pending, 0);
	panthor_sched_post_reset(ptdev, ret != 0);
	panthor_perf_post_reset(ptdev);
	drm_dev_exit(cookie);

	if (ret) {
		panthor_device_unplug(ptdev);
		drm_err(&ptdev->base, "Failed to boot MCU after reset, making device unusable.");
	}
}

static void panthor_device_free_page(struct drm_device *ddev, void *data)
{
	__free_page(data);
}

#define PANTHOR_POLICY_GROUPS_MAX	255

static int panthor_device_parse_mem_policy_groups(struct panthor_device *ptdev)
{
	struct device *dev = ptdev->base.dev;
	int group_count;
	u8 group_ids[PANTHOR_POLICY_GROUPS_MAX];
	u64 policy_group_valid_bits;
	int num_valid_groups = 0;
	int ret;

	u64 *group_bits __free(kvfree) = NULL;

	/* Initialize the policy_groups to a safe default state */
	ptdev->policy_group_valid_bits = 0ULL;
	ptdev->policy_groups_count = 0;
	ptdev->policy_groups = NULL;

	ret = of_property_read_u64(dev->of_node, "policy-group-valid-bits",
				   &policy_group_valid_bits);
	/* If this property is not present, silently skip policy group parsing */
	if (ret == -EINVAL)
		return 0;
	if (ret < 0) {
		drm_warn(&ptdev->base, "Failed to read policy-group-valid-bits property: %d", ret);
		return -EINVAL;
	}

	group_count = of_property_read_variable_u8_array(dev->of_node,
				"policy-group-ids", group_ids, 0,
				PANTHOR_POLICY_GROUPS_MAX);
	if (group_count < 0) {
		drm_warn(&ptdev->base,
			 "Failed to read policy-group-ids property: %d", group_count);
		return -EINVAL;
	}

	group_bits = kvmalloc_array(group_count, sizeof(u64), GFP_KERNEL);
	if (!group_bits)
		return -ENOMEM;

	ret = of_property_read_u64_array(dev->of_node, "policy-group-bits",
					 group_bits, group_count);
	if (ret < 0) {
		drm_warn(&ptdev->base, "Failed to read policy-group-bits property: %d", ret);
		return -EINVAL;
	}

	ptdev->policy_groups = drmm_kcalloc(&ptdev->base, group_count,
					    sizeof(*ptdev->policy_groups), GFP_KERNEL);
	if (!ptdev->policy_groups)
		return -ENOMEM;

	for (int i = 0; i < group_count; i++) {
		if (group_ids[i] == POLICY_GROUP_DEFAULT_ID) {
			drm_warn(&ptdev->base, "Skipping policy-group-id with reserved ID %d",
				 POLICY_GROUP_DEFAULT_ID);
			continue;
		}
		ptdev->policy_groups[num_valid_groups].id = group_ids[i];
		ptdev->policy_groups[num_valid_groups++].policy_bits = group_bits[i];
	}

	ptdev->policy_groups_count = num_valid_groups;
	ptdev->policy_group_valid_bits = policy_group_valid_bits;
	drm_info(&ptdev->base, "Parsed %d policy groups with valid bits mask 0x%llx",
		 num_valid_groups, policy_group_valid_bits);

	return 0;
}

/**
 * panthor_device_mem_policy_groups_lookup - Look up the policy bits for a given policy group ID.
 * @ptdev: The panthor device.
 * @policy_id: The policy group ID to look up.
 * @policy_bits: Holds the policy bits corresponding to the policy group ID.
 *
 * Lookup is said to be successful only if one of the following is met: `policy_id` is found in the
 * `ptdev->policy_groups`, or the `policy_id` matches `POLICY_GROUP_DEFAULT_ID`, or
 * `ptdev->policy_groups_count` is 0, in latter two cases the `policy_bits` will be set to
 * `POLICY_GROUP_DEFAULT_BITS`.
 *
 * Returns: true on success, false on failure.
 */
bool panthor_device_mem_policy_groups_lookup(struct panthor_device *ptdev, u8 policy_id,
					     u64 *policy_bits)
{
	*policy_bits = POLICY_GROUP_DEFAULT_BITS;

	if (policy_id == POLICY_GROUP_DEFAULT_ID)
		return true;

	for (int i = 0; i < ptdev->policy_groups_count; i++) {
		if (ptdev->policy_groups[i].id == policy_id) {
			*policy_bits = ptdev->policy_groups[i].policy_bits;
			return true;
		}
	}
	/**
	 * If the platform doesn't specify policy groups, let the lookup
	 * pass with `POLICY_GROUP_DEFAULT_BITS`, but log a warning.
	 */
	if (!ptdev->policy_groups_count) {
		drm_warn_once(&ptdev->base,
			      "platform not configured to support group_ids");
		return true;
	}

	return false;
}

int panthor_device_init(struct panthor_device *ptdev)
{
	u32 *dummy_page_virt;
	struct resource *res;
	struct page *p;
	u32 freq = 0;
	int ret;

	ret = panthor_device_parse_mem_policy_groups(ptdev);
	if (ret)
		return ret;

#ifdef CONFIG_ARM_ARCH_TIMER
	freq = arch_timer_get_cntfrq();
#endif

	if (drm_WARN(&ptdev->base, freq == 0, "%s", "System timer frequency unknown"))
		return -EIO;

	const u64 common_factor = gcd(NSEC_PER_SEC, freq);

	ptdev->gpu_to_cpu_time.multiplier = div64_u64(NSEC_PER_SEC, common_factor);
	ptdev->gpu_to_cpu_time.divisor = div64_u64(freq, common_factor);

	init_rwsem(&ptdev->protm.sync_lock);
	init_rwsem(&ptdev->fw_trace.mask_lock);
	init_completion(&ptdev->unplug.done);
	ret = drmm_mutex_init(&ptdev->base, &ptdev->unplug.lock);
	if (ret)
		return ret;

	ret = drmm_mutex_init(&ptdev->base, &ptdev->pm.mmio_lock);
	if (ret)
		return ret;

	ret = drmm_mutex_init(&ptdev->base, &ptdev->pm.state_lock);
	if (ret)
		return ret;

#ifdef CONFIG_DEBUG_FS
	drmm_mutex_init(&ptdev->base, &ptdev->gems.lock);
	INIT_LIST_HEAD(&ptdev->gems.node);
#endif

	atomic_set(&ptdev->pm.state, PANTHOR_DEVICE_PM_STATE_SUSPENDED);
	atomic_set(&ptdev->pm.target, PANTHOR_DEVICE_PM_STATE_SUSPENDED);
	atomic_set(&ptdev->pm.no_resume, 0);

	spin_lock_init(&ptdev->phys_mem_total_lock);
	ptdev->phys_mem_total = 0;

	p = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!p)
		return -ENOMEM;

	ptdev->pm.dummy_latest_flush = p;
	dummy_page_virt = page_address(p);
	ret = drmm_add_action_or_reset(&ptdev->base, panthor_device_free_page,
				       ptdev->pm.dummy_latest_flush);
	if (ret)
		return ret;

	ptdev->dummy_doorbell_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!ptdev->dummy_doorbell_page)
		return -ENOMEM;

	ret = drmm_add_action_or_reset(&ptdev->base, panthor_device_free_page,
				       ptdev->dummy_doorbell_page);
	if (ret)
		return ret;
	/*
	 * Set the dummy page holding the latest flush to 1. This will cause the
	 * flush to avoided as we know it isn't necessary if the submission
	 * happens while the dummy page is mapped. Zero cannot be used because
	 * that means 'always flush'.
	 */
	*dummy_page_virt = 1;

	INIT_WORK(&ptdev->reset.work, panthor_device_reset_work);
	ptdev->reset.wq = alloc_ordered_workqueue("panthor-reset-wq", 0);
	if (!ptdev->reset.wq)
		return -ENOMEM;

	spin_lock_init(&ptdev->reset.info_lock);
	_panthor_reset_info_init(&ptdev->reset.info, NULL, 0, NULL);

	ret = drmm_add_action_or_reset(&ptdev->base, panthor_device_reset_cleanup, NULL);
	if (ret)
		return ret;

	ret = panthor_clk_init(ptdev);
	if (ret)
		return ret;

	if (device_property_read_bool(ptdev->base.dev, "operating-points-v2")) {
		ret = panthor_devfreq_init(ptdev);
		if (ret)
			return ret;
	}

	ptdev->iomem = devm_platform_get_and_ioremap_resource(to_platform_device(ptdev->base.dev),
							      0, &res);
	if (IS_ERR(ptdev->iomem)) {
		ret = PTR_ERR(ptdev->iomem);
		goto exit_devfreq_term;
	}

	ptdev->phys_addr = res->start;

	ret = devm_pm_runtime_enable(ptdev->base.dev);
	if (ret)
		goto exit_devfreq_term;

	pm_runtime_allow(ptdev->base.dev);
	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		goto exit_devfreq_term;

	/* If PM is disabled, we need to call panthor_device_resume() manually. */
	if (!IS_ENABLED(CONFIG_PM)) {
		ret = panthor_device_resume(ptdev->base.dev);
		if (ret)
			goto exit_devfreq_term;
	}

	INIT_LIST_HEAD(&ptdev->device_list);

	/* If a protected heap name is specified but not found, defer the probe until created */
	if (protm_heap_name && strlen(protm_heap_name)) {
		ptdev->protm.heap = dma_heap_find(protm_heap_name);
		if (!ptdev->protm.heap) {
			drm_warn(&ptdev->base,
				 "Protected heap \'%s\' not (yet) available - deferring probe",
				 protm_heap_name);
			ret = -EPROBE_DEFER;
			goto err_rpm_put;
		}
	}
	ptdev->heap_purge_enabled = false;

	mutex_init(&ptdev->printer_lock);
	ptdev->printer = drm_info_printer(ptdev->base.dev);

	ret = panthor_hw_init(ptdev);
	if (ret)
		goto err_dma_heap_put;

	ret = panthor_aw_init(ptdev);
	if (ret)
		goto err_dma_heap_put;

	ret = panthor_hw_late_init(ptdev);
	if (ret)
		goto err_unplug_aw;

	ret = panthor_pwr_init(ptdev);
	if (ret)
		goto err_unplug_aw;

	ret = panthor_gpu_init(ptdev);
	if (ret)
		goto err_unplug_pwr;

	ret = panthor_gem_shrinker_init(ptdev);
	if (ret)
		goto err_unplug_gpu;

	ret = panthor_mmu_init(ptdev);
	if (ret)
		goto err_unplug_shrinker;

	ret = panthor_fw_init(ptdev);
	if (ret)
		goto err_unplug_mmu;

	ret = panthor_sched_init(ptdev);
	if (ret)
		goto err_unplug_fw;

	ret = panthor_perf_init(ptdev);
	if (ret)
		goto err_unplug_sched;

	ret = panthor_gpu_metrics_init(ptdev);
	if (ret)
		goto err_unplug_perf;

	/* ~3 frames */
	pm_runtime_set_autosuspend_delay(ptdev->base.dev, PANTHOR_AUTOSUSPEND_TIMEOUT_MS);
	pm_runtime_use_autosuspend(ptdev->base.dev);

	ptdev->always_on = false;

	ret = drm_dev_register(&ptdev->base, 0);
	if (ret)
		goto err_disable_autosuspend;

	ptdev->inited = true;

#if PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US <= (GPU_REQUEST_TIMEOUT_MS * USEC_PER_MSEC)
	drm_warn(&ptdev->base, "CONFIG_DRM_PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US(%u) is too small",
		 CONFIG_DRM_PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US);
#endif

	pm_runtime_put_autosuspend(ptdev->base.dev);

	return 0;

err_disable_autosuspend:
	pm_runtime_dont_use_autosuspend(ptdev->base.dev);
	panthor_gpu_metrics_unplug(ptdev);

err_unplug_perf:
	panthor_perf_unplug(ptdev);

err_unplug_sched:
	panthor_sched_unplug(ptdev);

err_unplug_fw:
	panthor_fw_unplug(ptdev);

err_unplug_mmu:
	panthor_mmu_unplug(ptdev);

err_unplug_shrinker:
	panthor_gem_shrinker_unplug(ptdev);

err_unplug_gpu:
	panthor_gpu_unplug(ptdev);

err_unplug_pwr:
	panthor_pwr_unplug(ptdev);

err_unplug_aw:
	panthor_aw_unplug(ptdev);

err_dma_heap_put:
	if (ptdev->protm.heap)
		dma_heap_put(ptdev->protm.heap);

err_rpm_put:
	pm_runtime_put_sync_suspend(ptdev->base.dev);

	mutex_destroy(&ptdev->printer_lock);

exit_devfreq_term:
	panthor_devfreq_term(ptdev);

	return ret;
}

void panthor_device_post_init(struct panthor_device *ptdev)
{
	if (panthor_fw_trace_is_active(ptdev))
		panthor_fw_enable_trace(ptdev);

	if (trace_gpu_work_period_enabled())
		panthor_gpu_metrics_enable(ptdev);
}

void gpu_write(struct panthor_device *ptdev, u32 reg, u32 data)
{
	if (!panthor_has_gpu_reg_access(ptdev, reg))
		return;

	writel(data, ptdev->iomem + reg);

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
	panthor_kunit_helper_on_write(ptdev, reg, data);
#endif
}

#define PANTHOR_EXCEPTION(id) \
	[DRM_PANTHOR_EXCEPTION_ ## id] = { \
		.name = #id, \
	}

struct panthor_exception_info {
	const char *name;
};

static const struct panthor_exception_info panthor_exception_infos[] = {
	PANTHOR_EXCEPTION(OK),
	PANTHOR_EXCEPTION(TERMINATED),
	PANTHOR_EXCEPTION(KABOOM),
	PANTHOR_EXCEPTION(EUREKA),
	PANTHOR_EXCEPTION(ACTIVE),
	PANTHOR_EXCEPTION(CS_RESOURCE_TERMINATED),
	PANTHOR_EXCEPTION(CS_CONFIG_FAULT),
	PANTHOR_EXCEPTION(CS_UNRECOVERABLE),
	PANTHOR_EXCEPTION(CS_ENDPOINT_FAULT),
	PANTHOR_EXCEPTION(CS_BUS_FAULT),
	PANTHOR_EXCEPTION(CS_INVALID_INSTRUCTION),
	PANTHOR_EXCEPTION(CS_CALL_STACK_OVERFLOW),
	PANTHOR_EXCEPTION(CS_INHERIT_FAULT),
	PANTHOR_EXCEPTION(CS_INVALID_SYNC),
	PANTHOR_EXCEPTION(INSTR_INVALID_PC),
	PANTHOR_EXCEPTION(INSTR_INVALID_ENC),
	PANTHOR_EXCEPTION(INSTR_BARRIER_FAULT),
	PANTHOR_EXCEPTION(RT_STACK_OVERFLOW),
	PANTHOR_EXCEPTION(DATA_INVALID_FAULT),
	PANTHOR_EXCEPTION(TILE_RANGE_FAULT),
	PANTHOR_EXCEPTION(ADDR_RANGE_FAULT),
	PANTHOR_EXCEPTION(IMPRECISE_FAULT),
	PANTHOR_EXCEPTION(OUT_OF_MEMORY),
	PANTHOR_EXCEPTION(NX_DATA_INVALID_FAULT),
	PANTHOR_EXCEPTION(NX_TSU_SPACE_FAULT),
	PANTHOR_EXCEPTION(NX_TSU_INVALID_ENC),
	PANTHOR_EXCEPTION(NX_WEIGHT_STREAM_ERROR),
	PANTHOR_EXCEPTION(FIRMWARE_INTERNAL_ERROR),
	PANTHOR_EXCEPTION(RESOURCE_EVICTION_TIMEOUT),
	PANTHOR_EXCEPTION(GPU_BUS_FAULT),
	PANTHOR_EXCEPTION(GPU_SHAREABILITY_FAULT),
	PANTHOR_EXCEPTION(SYSTEM_SHAREABILITY_FAULT),
	PANTHOR_EXCEPTION(GPU_CACHEABILITY_FAULT),
	PANTHOR_EXCEPTION(TRANSLATION_FAULT_0),
	PANTHOR_EXCEPTION(TRANSLATION_FAULT_1),
	PANTHOR_EXCEPTION(TRANSLATION_FAULT_2),
	PANTHOR_EXCEPTION(TRANSLATION_FAULT_3),
	PANTHOR_EXCEPTION(TRANSLATION_FAULT_4),
	PANTHOR_EXCEPTION(PERMISSION_FAULT_0),
	PANTHOR_EXCEPTION(PERMISSION_FAULT_1),
	PANTHOR_EXCEPTION(PERMISSION_FAULT_2),
	PANTHOR_EXCEPTION(PERMISSION_FAULT_3),
	PANTHOR_EXCEPTION(ACCESS_FLAG_1),
	PANTHOR_EXCEPTION(ACCESS_FLAG_2),
	PANTHOR_EXCEPTION(ACCESS_FLAG_3),
	PANTHOR_EXCEPTION(ADDRESS_SIZE_FAULT_IN),
	PANTHOR_EXCEPTION(ADDRESS_SIZE_FAULT_OUT0),
	PANTHOR_EXCEPTION(ADDRESS_SIZE_FAULT_OUT1),
	PANTHOR_EXCEPTION(ADDRESS_SIZE_FAULT_OUT2),
	PANTHOR_EXCEPTION(ADDRESS_SIZE_FAULT_OUT3),
	PANTHOR_EXCEPTION(MEMORY_ATTRIBUTE_FAULT_0),
	PANTHOR_EXCEPTION(MEMORY_ATTRIBUTE_FAULT_1),
	PANTHOR_EXCEPTION(MEMORY_ATTRIBUTE_FAULT_2),
	PANTHOR_EXCEPTION(MEMORY_ATTRIBUTE_FAULT_3),
};

const char *panthor_exception_name(struct panthor_device *ptdev, u32 exception_code)
{
	if (exception_code >= ARRAY_SIZE(panthor_exception_infos) ||
	    !panthor_exception_infos[exception_code].name)
		return "Unknown exception type";

	return panthor_exception_infos[exception_code].name;
}

const char *panthor_access_type_name(struct panthor_device *ptdev,
				     u32 access_type)
{
	switch (access_type) {
	case AS_FAULTSTATUS_ACCESS_TYPE_ATOMIC:
		return "ATOMIC";
	case AS_FAULTSTATUS_ACCESS_TYPE_READ:
		return "READ";
	case AS_FAULTSTATUS_ACCESS_TYPE_WRITE:
		return "WRITE";
	case AS_FAULTSTATUS_ACCESS_TYPE_EX:
		return "EXECUTE";
	default:
		drm_WARN_ON(&ptdev->base, 1);
		return NULL;
	}
}

#define PANTHOR_SOURCE(value, nm, desc) \
	[value] = { \
		.name = nm, \
		.description = desc, \
	}

struct panthor_fault_source_desc {
	const char *name;
	const char *description;
};

static const struct panthor_fault_source_desc *get_arr_element(
	const struct panthor_fault_source_desc *arr, size_t size, const u8 idx)
{
	if (idx < size)
		return &arr[idx];
	else
		return NULL;
}

#define GET_ARR(arr, idx) get_arr_element(arr, ARRAY_SIZE(arr), idx)

static const struct panthor_fault_source_desc panthor_fault_source_sc_biu_r_t_10[] = {
	PANTHOR_SOURCE(0x0, "ic0", "Execution Engine 0 Instruction Cache"),
	PANTHOR_SOURCE(0x1, "ic1", "Execution Engine 1 Instruction Cache"),
	PANTHOR_SOURCE(0x2, "adc", "Attribute Descriptor Cache"),
	PANTHOR_SOURCE(0x4, "scm", "Shader Context Manager"),
	PANTHOR_SOURCE(0x5, "vl", "Vertex Loader"), /* not valid since 12.x */
	PANTHOR_SOURCE(0x6, "plr", "Polygon List Reader"),
	PANTHOR_SOURCE(0x7, "fsdc", "Fragment Shared Descriptor Cache"),
	PANTHOR_SOURCE(0x8, "lsc", "Load Store Cache"),
	PANTHOR_SOURCE(0x9, "cse", "Compute Shader Endpoint"),
	PANTHOR_SOURCE(0xa, "tb", "Tile Buffer"),
	PANTHOR_SOURCE(0xb, "tmdi", "Texture Mapper Descriptor Interface"),
	PANTHOR_SOURCE(0xc, "tmu0", "Texture Cache Uncompressed 0"),
	PANTHOR_SOURCE(0xd, "tmu1", "Texture Cache Uncompressed 1"),
	PANTHOR_SOURCE(0xe, "tma2", "Texture Cache AFBC 0"),
	PANTHOR_SOURCE(0xf, "tma3", "Texture Cache AFBC 1"),
};

static const struct panthor_fault_source_desc panthor_fault_source_sc_biu_w_t_10[] = {
	PANTHOR_SOURCE(0x0, "pcb", "Performance Counter Block"),
	PANTHOR_SOURCE(0x8, "lsc", "Load Store Cache"),
	PANTHOR_SOURCE(0xc, "tb0", "Tile Buffer, entry 0"),
	PANTHOR_SOURCE(0xd, "tb1", "Tile Buffer, entry 1"),
	PANTHOR_SOURCE(0xe, "tb2", "Tile Buffer, entry 2"),
	PANTHOR_SOURCE(0xf, "tb3", "Tile Buffer, entry 3"),
};

static const struct panthor_fault_source_desc panthor_fault_source_tiler_r_t_10[] = {
	PANTHOR_SOURCE(0x0, "pf", "Primitive fetcher (position data)"),
	PANTHOR_SOURCE(0x1, "pcache", "Pointer cache (polygon list pointers)"),
	PANTHOR_SOURCE(0x2, "tcu", "Tiler control unit (descriptors)"),
	PANTHOR_SOURCE(0x3, "idx", "Index array"),
};

static const struct panthor_fault_source_desc panthor_fault_source_tiler_w_t_10[] = {
	PANTHOR_SOURCE(0x1, "pcache_wb",
		"Pointer cache (polygon list pointers), write back (polygon list and positions)"),
	PANTHOR_SOURCE(0x2, "tcu_pcb", "Tiler control unit (descriptors), Performance Counters"),
};

static const struct panthor_fault_source_desc panthor_fault_source_csf_r_t_10[] = {
	PANTHOR_SOURCE(0x0, "pref0", "CSHW instruction prefetcher"),
	PANTHOR_SOURCE(0x4, "iter0", "CSHW iterator"),
	PANTHOR_SOURCE(0xc, "lsu", "CSHW load/store unit"),
	PANTHOR_SOURCE(0xd, "mcu", "MCU (firmware)"),
};

static const struct panthor_fault_source_desc panthor_fault_source_csf_w_t_10[] = {
	PANTHOR_SOURCE(0x8, "pcb0", "Performance Counters"),
	PANTHOR_SOURCE(0xc, "lsu", "CSHW load/store unit"),
	PANTHOR_SOURCE(0xd, "mcu", "MCU/FW"),
};

static u8 panthor_fault_source_id_internal_requester_10(u16 source_id)
{
	return (source_id & GENMASK(7, 4)) >> 4;
}

static u8 panthor_fault_source_id_utlb_id_10(u16 source_id)
{
	return (source_id & GENMASK(8, 8)) >> 8;
}

static u8 panthor_fault_source_id_core_id_10(u16 source_id)
{
	return (source_id & GENMASK(15, 9)) >> 9;
}

void panthor_device_fault_source_show_10(struct panthor_device *ptdev,
					 u32 source_id,
					 u32 access_type)
{
	const u8 int_req = panthor_fault_source_id_internal_requester_10(source_id);
	const u8 utlb_id = panthor_fault_source_id_utlb_id_10(source_id);
	const u8 core_id = panthor_fault_source_id_core_id_10(source_id);
	const struct panthor_fault_source_desc *req = NULL;
	const char *name = "invalid value";
	const char *description = "invalid value";

	if (core_id >= 0x0 && core_id < 0x20) {
		if (utlb_id == 0) {
			switch (access_type) {
			case AS_FAULTSTATUS_ACCESS_TYPE_READ:
			case AS_FAULTSTATUS_ACCESS_TYPE_EX:
				if (int_req == 0x5 && ptdev->gpu_id.arch_major >= 12)
					; /* not valid since 12.x */
				else
					req = GET_ARR(panthor_fault_source_sc_biu_r_t_10, int_req);
				break;
			case AS_FAULTSTATUS_ACCESS_TYPE_WRITE:
				req = GET_ARR(panthor_fault_source_sc_biu_w_t_10, int_req);
				break;
			}

			if (req && req->name) {
				name = req->name;
				description = req->description;
			}

			drm_err(&ptdev->base,
				"Source id 0x%04X: core type: shader core, shader core index: 0x%X, requester: %s (%s)",
				source_id, core_id, name, description);
		} else {
			drm_err(&ptdev->base,
				"Source id 0x%04X: core type: shader core, shader core index: 0x%X, requester: load/store cache",
				source_id, core_id);
		}
	} else if (core_id >= 0x20 && core_id < 0x30 && (core_id & 1) == 1) {
		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: level 2 cache, slice index: %u",
			source_id, (0x2f - core_id) >> 1);
	} else if (core_id == 0x30) {
		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: memory system",
			source_id);
	} else if (core_id == 0x33) {
		if (utlb_id == 0) {
			switch (access_type) {
			case AS_FAULTSTATUS_ACCESS_TYPE_READ:
				req = GET_ARR(panthor_fault_source_tiler_r_t_10, int_req);
				break;
			case AS_FAULTSTATUS_ACCESS_TYPE_WRITE:
				req = GET_ARR(panthor_fault_source_tiler_w_t_10, int_req);
				break;
			}

			if (req && req->name) {
				name = req->name;
				description = req->description;
			}

			drm_err(&ptdev->base,
				"Source id 0x%04X: core type: tiler, requester: %s (%s)",
				source_id, name, description);
		} else {
			drm_err(&ptdev->base,
				"Source id 0x%04X: core type: tiler",
				source_id);
		}
	} else if (core_id == 0x37) {
		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: MMU",
			source_id);
	} else if (core_id == 0x3e) {
		switch (access_type) {
		case AS_FAULTSTATUS_ACCESS_TYPE_READ:
			req = GET_ARR(panthor_fault_source_csf_r_t_10, int_req);
			break;
		case AS_FAULTSTATUS_ACCESS_TYPE_WRITE:
			req = GET_ARR(panthor_fault_source_csf_w_t_10, int_req);
			break;
		}

		if (req && req->name) {
			name = req->name;
			description = req->description;
		}

		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: CSF, JASID: %s, requester: %s (%s)",
			source_id, utlb_id == 0 ? "0" : "!0", name, description);
	} else {
		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: invalid",
			source_id);
	}
}

static const struct panthor_fault_source_desc panthor_fault_source_shader_r_t_14[] = {
	PANTHOR_SOURCE(0x0, "ic0", "Execution Engine 0 Instruction Cache"),
	PANTHOR_SOURCE(0x1, "ic1", "Execution Engine 1 Instruction Cache"),
	PANTHOR_SOURCE(0x2, "adc", "Attribute Descriptor Cache"),
	PANTHOR_SOURCE(0x3, "rtas", "Ray tracing acceleration structure"),
	PANTHOR_SOURCE(0x4, "scm", "Shader Context Manager"),
	PANTHOR_SOURCE(0x5, "nx", "Neural Accelerator"),
	PANTHOR_SOURCE(0x6, "plr", "Polygon List Reader"),
	PANTHOR_SOURCE(0x7, "fsdc", "Fragment Shared Descriptor Cache"),
	PANTHOR_SOURCE(0xc, "tex0", "Texture interface 0"),
	PANTHOR_SOURCE(0xd, "tex1", "Texture interface 1"),
	PANTHOR_SOURCE(0xe, "tex2", "Texture interface 2"),
	PANTHOR_SOURCE(0xf, "tex3", "Texture interface 3"),
	PANTHOR_SOURCE(0x10, "lsc", "Load/store cache"),
};

static const struct panthor_fault_source_desc panthor_fault_source_shader_w_t_14[] = {
	PANTHOR_SOURCE(0x0, "pcb", "Performance Counter Block"),
	PANTHOR_SOURCE(0x4, "nx", "Neural Accelerator"),
	PANTHOR_SOURCE(0xc, "tb0", "Tile Buffer, entry 0"),
	PANTHOR_SOURCE(0xd, "tb1", "Tile Buffer, entry 1"),
	PANTHOR_SOURCE(0xe, "tb2", "Tile Buffer, entry 2"),
	PANTHOR_SOURCE(0xf, "tb3", "Tile Buffer, entry 3"),
	PANTHOR_SOURCE(0x10, "lsc", "Load/store cache"),
};

static const struct panthor_fault_source_desc panthor_fault_source_tiler_r_t_14[] = {
	PANTHOR_SOURCE(0x0, "pf", "Primitive fetcher (position data)"),
	PANTHOR_SOURCE(0x1, "pcache", "Pointer cache (polygon list pointers)"),
	PANTHOR_SOURCE(0x2, "tcu", "Tiler control unit (descriptors)"),
	PANTHOR_SOURCE(0x3, "idx", "Index array"),
};

static const struct panthor_fault_source_desc panthor_fault_source_tiler_w_t_14[] = {
	PANTHOR_SOURCE(0x1, "pcache_wb",
		"Pointer cache (polygon list pointers), write back (polygon list and positions)"),
	PANTHOR_SOURCE(0x2, "tcu_pcb", "Tiler control unit (descriptors), Performance Counters"),
	PANTHOR_SOURCE(0x10, "plw", "Polygon list writer"),
};

static const struct panthor_fault_source_desc panthor_fault_source_csf_r_t_14[] = {
	PANTHOR_SOURCE(0x0, "pref0_jasid0", "CSHW instruction prefetcher, JASID 0"),
	PANTHOR_SOURCE(0x4, "iter0_jasid0", "CSHW iterator, JASID 0"),
	PANTHOR_SOURCE(0xc, "lsu_jasid0", "CSHW load/store unit, JASID 0"),
	PANTHOR_SOURCE(0xd, "mcu_jasid0", "MCU (firmware), JASID 0"),
	PANTHOR_SOURCE(0x10, "pref0_other", "CSHW instruction prefetcher, JASID > 0"),
	PANTHOR_SOURCE(0x14, "iter0_other", "CSHW iterator, JASID > 0"),
	PANTHOR_SOURCE(0x1c, "lsu_other", "CSHW load/store unit, JASID > 0"),
	PANTHOR_SOURCE(0x1d, "mcu_other", "MCU (firmware), JASID > 0"),
};

static const struct panthor_fault_source_desc panthor_fault_source_csf_w_t_14[] = {
	PANTHOR_SOURCE(0x8, "pcb0_jasid0", "Performance Counters, JASID 0"),
	PANTHOR_SOURCE(0xc, "lsu_jasid0", "CSHW load/store unit, JASID 0"),
	PANTHOR_SOURCE(0xd, "mcu_jasid0", "MCU/FW, JASID 0"),
	PANTHOR_SOURCE(0x18, "pcb0_other", "Performance Counters, JASID > 0"),
	PANTHOR_SOURCE(0x1c, "lsu_other", "CSHW load/store unit, JASID > 0"),
	PANTHOR_SOURCE(0x1d, "mcu_other", "MCU/FW, JASID > 0"),
};

static u8 panthor_fault_source_id_internal_requester_14(u16 source_id)
{
	return (source_id & GENMASK(5, 0)) >> 0;
}

static u8 panthor_fault_source_id_core_index_14(u16 source_id)
{
	return (source_id & GENMASK(11, 6)) >> 6;
}

static u8 panthor_fault_source_id_core_type_14(u16 source_id)
{
	return (source_id & GENMASK(15, 12)) >> 12;
}

void panthor_device_fault_source_show_14(struct panthor_device *ptdev,
					 u32 source_id,
					 u32 access_type)
{
	const u8 int_req = panthor_fault_source_id_internal_requester_14(source_id);
	const u8 core_index = panthor_fault_source_id_core_index_14(source_id);
	const u8 core_type = panthor_fault_source_id_core_type_14(source_id);
	const struct panthor_fault_source_desc *req = NULL;
	const char *name = "invalid value";
	const char *description = "invalid value";

	if (core_type == 0x0) {
		switch (access_type) {
		case AS_FAULTSTATUS_ACCESS_TYPE_READ:
		case AS_FAULTSTATUS_ACCESS_TYPE_EX:
			req = GET_ARR(panthor_fault_source_shader_r_t_14, int_req);
			break;
		case AS_FAULTSTATUS_ACCESS_TYPE_WRITE:
		case AS_FAULTSTATUS_ACCESS_TYPE_ATOMIC:
			req = GET_ARR(panthor_fault_source_shader_w_t_14, int_req);
			break;
		}

		if (req && req->name) {
			name = req->name;
			description = req->description;
		}

		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: shader core, shader core index: 0x%X, requester: %s (%s)",
			source_id, core_index, name, description);
	} else if (core_type == 0x1) {
		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: level 2 cache, slice index: 0x%X",
			source_id, core_index);
	} else if (core_type == 0x2) {
		switch (access_type) {
		case AS_FAULTSTATUS_ACCESS_TYPE_READ:
			req = GET_ARR(panthor_fault_source_tiler_r_t_14, int_req);
			break;
		case AS_FAULTSTATUS_ACCESS_TYPE_WRITE:
			req = GET_ARR(panthor_fault_source_tiler_w_t_14, int_req);
			break;
		}

		if (req && req->name) {
			name = req->name;
			description = req->description;
		}

		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: tiler, requester: %s (%s)",
			source_id, name, description);
	} else if (core_type == 0x3) {
		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: MMU",
			source_id);
	} else if (core_type == 0x4) {
		switch (access_type) {
		case AS_FAULTSTATUS_ACCESS_TYPE_READ:
			req = GET_ARR(panthor_fault_source_csf_r_t_14, int_req);
			break;
		case AS_FAULTSTATUS_ACCESS_TYPE_WRITE:
			req = GET_ARR(panthor_fault_source_csf_w_t_14, int_req);
			break;
		}

		if (req && req->name) {
			name = req->name;
			description = req->description;
		}

		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: CSF, requester: %s (%s)",
			source_id, name, description);
	} else if (core_type == 0x5) {
		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: memory system",
			source_id);
	} else {
		drm_err(&ptdev->base,
			"Source id 0x%04X: core type: invalid",
			source_id);
	}
}



static void invalidate_user_mmio_mappings(struct panthor_device *ptdev,
					  bool mmio_access_allowed)
{
	guard(mutex)(&ptdev->pm.mmio_lock);

	ptdev->pm.mmio_access_allowed = mmio_access_allowed;
	unmap_mapping_range(ptdev->base.anon_inode->i_mapping,
			    DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET, PAGE_SIZE, 1);

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED)) {
		/* Return early if GPU suspend is not supported as invalidation
		 * will be done individually for the groups on their suspend and
		 * resume.
		 */
		if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PWR_CONTROL))
			return;

		unmap_mapping_range(ptdev->base.anon_inode->i_mapping,
				    PANTHOR_DOORBELL_OFFSET_START,
				    PANTHOR_DOORBELL_OFFSET_END - PANTHOR_DOORBELL_OFFSET_START, 1);
	}
}

static vm_fault_t panthor_mmio_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct panthor_file *pfile = vma->vm_private_data;
	struct panthor_device *ptdev = pfile->ptdev;
	u64 offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
	unsigned long pfn;
	pgprot_t pgprot;
	vm_fault_t ret;
	int cookie;
	u32 gid;
	u8 doorbell_id;

	trace_panthor_device_generic_work_guard(ptdev, "memory", "vm_fault_handler");

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return VM_FAULT_SIGBUS;

	switch (offset) {
	case DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET:
		mutex_lock(&ptdev->pm.mmio_lock);

		pgprot = vma->vm_page_prot;

		if (ptdev->pm.mmio_access_allowed) {
			pfn = __phys_to_pfn(ptdev->phys_addr + CSF_GPU_LATEST_FLUSH_ID);
			pgprot = pgprot_noncached(pgprot);
		} else {
			pfn = page_to_pfn(ptdev->pm.dummy_latest_flush);
		}

		ret = vmf_insert_pfn_prot(vma, vmf->address, pfn, pgprot);

		mutex_unlock(&ptdev->pm.mmio_lock);

		break;

	case PANTHOR_DOORBELL_OFFSET_START ... (PANTHOR_DOORBELL_OFFSET_END - 1):
		gid = PANTHOR_DOORBELL_GROUP_FROM_OFFSET(offset) + 1;

		doorbell_id = panthor_sched_doorbell_id(pfile, gid);
		if (doorbell_id != (u8)-1)
			pfn = PHYS_PFN(ptdev->phys_addr + CSF_DOORBELL(doorbell_id));
		else
			pfn = page_to_pfn(ptdev->dummy_doorbell_page);

		ret = vmf_insert_pfn_prot(vma, vmf->address, pfn,
					  pgprot_device(vma->vm_page_prot));

		break;

	default:
		ret = VM_FAULT_SIGBUS;
	}

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED) &&
	    vma->vm_pgoff == panthor_sched_get_glb_user_output_mmap_offset(pfile))
		ret = panthor_sched_handle_glb_user_output_fault(pfile, vmf);

	drm_dev_exit(cookie);
	return ret;
}

static const struct vm_operations_struct panthor_mmio_vm_ops = {
	.fault = panthor_mmio_vm_fault,
};

int panthor_device_mmap_io(struct panthor_file *pfile, struct vm_area_struct *vma)
{
	u64 offset = (u64)vma->vm_pgoff << PAGE_SHIFT;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "memory", "mmap_io");

	if ((vma->vm_flags & VM_SHARED) == 0)
		return -EINVAL;

	switch (offset) {
	case DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET:
		if (vma->vm_end - vma->vm_start != PAGE_SIZE ||
		    (vma->vm_flags & (VM_WRITE | VM_EXEC)))
			return -EINVAL;
		vm_flags_clear(vma, VM_MAYWRITE);

		break;

	case PANTHOR_DOORBELL_OFFSET_START ... (PANTHOR_DOORBELL_OFFSET_END - 1):
		if (vma->vm_end - vma->vm_start != PAGE_SIZE ||
		    (vma->vm_flags & (VM_READ | VM_EXEC)))
			return -EINVAL;

		break;

	case DRM_PANTHOR_GLB_USER_OUTPUT_MMIO_OFFSET:
		if (!panthor_hw_has_feature(pfile->ptdev, PANTHOR_HW_FEATURE_FW_SCHED))
			return -EINVAL;
		if (vma->vm_end - vma->vm_start != PAGE_SIZE ||
		    (vma->vm_flags & (VM_WRITE | VM_EXEC)))
			return -EINVAL;
		vm_flags_clear(vma, VM_MAYWRITE);
		/* Update the file offset to the globally unique value allocated
		 * for the userspace mapping of the GLB_USER_OUTPUT_BLOCK.
		 */
		vma->vm_pgoff = panthor_sched_get_glb_user_output_mmap_offset(pfile);
		break;

	case PANTHOR_USER_IO_OFFSET_START ... (PANTHOR_USER_IO_OFFSET_END - 1):
		if (!panthor_hw_has_feature(pfile->ptdev, PANTHOR_HW_FEATURE_FW_SCHED))
			return -EINVAL;
		return panthor_sched_handle_user_io_pages_mapping(pfile, vma);
	default:
		return -EINVAL;
	}

	/* Defer actual mapping to the fault handler. */
	vma->vm_private_data = pfile;
	vma->vm_ops = &panthor_mmio_vm_ops;
	vm_flags_set(vma,
		     VM_IO | VM_DONTCOPY | VM_DONTEXPAND |
		     VM_NORESERVE | VM_DONTDUMP | VM_PFNMAP);
	return 0;
}

static int panthor_resume(struct panthor_device *ptdev)
{
	int ret;

	ret = panthor_clk_resume(ptdev);
	if (ret)
		goto err_set_suspended;

	panthor_devfreq_resume(ptdev);

	if (panthor_device_is_initialized(ptdev)) {

		/* If there was a reset pending at the time we suspended the
		 * device, we force a slow reset.
		 */
		if (atomic_read(&ptdev->reset.pending)) {
			ptdev->fw->fast_reset = false;
			atomic_set(&ptdev->reset.pending, 0);
		}

		ret = panthor_aw_resume(ptdev);
		if (ret)
			goto err_suspend_devfreq;

		/* Clear all IOMEM mappings pointing to this device after we've
		 * resumed the clocks. This way the fake mappings pointing to the
		 * dummy pages are removed and the real iomem mapping will be
		 * restored on next access.
		 */
		invalidate_user_mmio_mappings(ptdev, true);

		panthor_update_timestamp_offset(ptdev);
		panthor_pwr_resume(ptdev);
		panthor_hw_resume(ptdev);
		panthor_gpu_resume(ptdev);
		panthor_mmu_resume(ptdev);

		ret = panthor_fw_resume(ptdev);
		if (!ret) {
			panthor_sched_resume(ptdev);
			panthor_perf_resume(ptdev);
		} else {
			drm_err(&ptdev->base, "panthor_fw_resume failed: %d", ret);
			panthor_mmu_suspend(ptdev);
			panthor_gpu_suspend(ptdev);
		}

		if (ret)
			goto err_invalidate_mmio;
	}

	return 0;

err_invalidate_mmio:
	/* Clear all IOMEM mappings pointing to this device before we
	 * shutdown the clocks.
	 */
	invalidate_user_mmio_mappings(ptdev, false);

err_suspend_devfreq:
	panthor_devfreq_suspend(ptdev);

	panthor_clk_suspend(ptdev);

err_set_suspended:
	atomic_set(&ptdev->pm.recovery_needed, 1);
	return ret;
}

/**
 * panthor_suspend - Suspend Panthor driver components.
 *
 * @ptdev: Panthor device pointer.
 *
 * Returns: 0 on success, 1 if scheduler resume is needed, negative error code
 * on failure.
 */
static int panthor_suspend(struct panthor_device *ptdev)
{
	bool resume = false;

	trace_panthor_device_power_suspend_guard(ptdev);

	if (panthor_device_is_initialized(ptdev)) {
		cancel_work_sync(&ptdev->reset.work);

		panthor_perf_suspend(ptdev);
		/* We prepare everything as if we were resetting the GPU.
		 * The end of the reset will happen in the resume path though.
		 */
		if (panthor_sched_suspend(ptdev) != 0)
			resume = true;

		panthor_fw_suspend(ptdev);
		panthor_mmu_suspend(ptdev);
		panthor_gpu_suspend(ptdev);
		panthor_pwr_suspend(ptdev);
	}

	panthor_devfreq_suspend(ptdev);

	/* Clear all IOMEM mappings pointing to this device before we
	 * shutdown the clocks. Failing to do that results in external
	 * aborts when the process accesses the iomem region.
	 * We change the state and call unmap_mapping_range() with the
	 * mmio_lock held to make sure the vm_fault handler won't set up
	 * invalid mappings.
	 */
	if (panthor_device_is_initialized(ptdev))
		invalidate_user_mmio_mappings(ptdev, false);

	if (panthor_device_is_initialized(ptdev))
		panthor_aw_suspend(ptdev);

	panthor_clk_suspend(ptdev);

	return resume;
}

/**
 * __panthor_pm_runtime_wait_enabled - wait until RPM is enabled
 *
 * @ptdev: Panthor device pointer.
 *
 * Return: 0 on success, -ETIMEDOUT the wait times out.
 */
static int __panthor_pm_runtime_wait_enabled(struct panthor_device *ptdev)
{
	int enabled;

	return read_poll_timeout(pm_runtime_enabled, enabled,
				enabled,
				PANTHOR_PM_ENABLE_WAIT_DELAY_US,
				PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US,
				false, ptdev->base.dev);
}

static int __panthor_pm_runtime_resume_and_get(struct panthor_device *ptdev)
{
	int ret;

	ret = pm_runtime_resume_and_get(ptdev->base.dev);
	if (ret)
		return ret;

	if (unlikely(!pm_runtime_enabled(ptdev->base.dev))) {
		pm_runtime_put_noidle(ptdev->base.dev);
		return -EAGAIN;
	}

	return 0;
}

/**
 * panthor_pm_runtime_resume_and_get() - resume-and-get only when RPM is enabled
 *
 * @ptdev: Panthor device pointer.
 *
 * Retries pm_runtime_resume_and_get() if it succeeds while runtime PM is
 * temporarily disabled (e.g. during pm_runtime_force_suspend()).
 *
 * Return: 0 on success, -ETIMEDOUT the wait times out, -EAGAIN if RPM was re-disabled
 */
int panthor_pm_runtime_resume_and_get(struct panthor_device *ptdev)
{
	int ret;

	ret = __panthor_pm_runtime_resume_and_get(ptdev);
	if (ret != -EAGAIN)
		return ret;

	/* RPM is disabled, but the runtime status is still ACTIVE.
	 * This can happen in the window after pm_runtime_force_suspend()
	 * has disabled RPM and run runtime_suspend() callback, but before
	 * pm_runtime_enable() is called from panthor_aw_suspend_work().
	 *
	 * In that case, poll until RPM is re-enabled before proceeding.
	 */
	ret = __panthor_pm_runtime_wait_enabled(ptdev);
	if (ret)
		return ret;

	/* Try again now that RPM is enabled */
	return __panthor_pm_runtime_resume_and_get(ptdev);
}

static int panthor_pm_get_usage_count_threshold(struct panthor_device *ptdev)
{
	struct device *dev = ptdev->base.dev;
	int threshold = 0;

	/* System suspend increases pm.usage_count. */
	if (ptdev->pm.is_system_suspending)
		threshold++;

	/* always_on (i.e. runtime control set to 'on') increases pm.usage_count. */
	if (ptdev->always_on)
		threshold++;

	/* panthor_device_unplug() will not release runtime PM reference until
	 * AW is closed.
	 */
	if (drm_dev_is_unplugged(&ptdev->base))
		threshold++;

	/* Negative autosuspend_delay increases pm.usage_count to avoid suspend. */
	if (dev->power.autosuspend_delay < 0)
		threshold++;

	return threshold;
}

static bool __panthor_pm_runtime_can_suspend(struct panthor_device *ptdev)
{
	struct device *dev = ptdev->base.dev;

	return atomic_read(&dev->power.usage_count) <=
	       panthor_pm_get_usage_count_threshold(ptdev);
}

/**
 * __panthor_pm_runtime_wait_to_suspend - wait until OK to start suspend
 *
 * @ptdev: Panthor device pointer.
 *
 * Return: 0 on success, -ETIMEDOUT the wait times out.
 */
static int __panthor_pm_runtime_wait_to_suspend(struct panthor_device *ptdev)
{
	struct device *dev = ptdev->base.dev;
	bool can_suspend;

	if (read_poll_timeout_atomic(__panthor_pm_runtime_can_suspend, can_suspend,
				      can_suspend, PANTHOR_PM_USAGE_COUNT_WAIT_DELAY_US,
				      PANTHOR_PM_USAGE_COUNT_WAIT_TIMEOUT_US, false,
				      ptdev)) {
		if (!__panthor_pm_runtime_can_suspend(ptdev)) {
			drm_err(&ptdev->base,
				"Timeout waiting for usage_count (%d) <= %d",
				atomic_read(&dev->power.usage_count),
				panthor_pm_get_usage_count_threshold(ptdev));
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static bool __panthor_pm_transitioning(struct panthor_device *ptdev)
{
	return atomic_read(&ptdev->pm.state) != atomic_read(&ptdev->pm.target);
}

/**
 * __panthor_pm_wait_transition_complete - wait for existing PM state transition to complete
 *
 * @ptdev: Panthor device pointer.
 *
 * Return: 0 on success, -ETIMEDOUT the wait times out.
 */
static int __panthor_pm_wait_transition_complete(struct panthor_device *ptdev)
{
	bool transitioning;

	if (read_poll_timeout_atomic(
		    __panthor_pm_transitioning, transitioning, !transitioning,
		    PANTHOR_PM_TRANSITION_WAIT_DELAY_US, PANTHOR_PM_TRANSITION_WAIT_TIMEOUT_US,
		    false, ptdev)) {
		if (__panthor_pm_transitioning(ptdev)) {
			drm_err(&ptdev->base,
				"Timeout waiting for PM transition %d -> %d",
				atomic_read(&ptdev->pm.state),
				atomic_read(&ptdev->pm.target));
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static bool __panthor_pm_can_resume(struct panthor_device *ptdev)
{
	return !atomic_read(&ptdev->pm.no_resume) && !__panthor_pm_transitioning(ptdev);
}

static int __panthor_pm_wait_can_resume(struct panthor_device *ptdev)
{
	bool can_resume;

	if (read_poll_timeout_atomic(__panthor_pm_can_resume, can_resume, can_resume,
				      PANTHOR_PM_TRANSITION_WAIT_DELAY_US,
				      PANTHOR_PM_TRANSITION_WAIT_TIMEOUT_US, false,
				      ptdev)) {
		if (!__panthor_pm_can_resume(ptdev)) {
			drm_err(&ptdev->base, "Timeout waiting for NO_RESUME to be cleared");
			return -ETIMEDOUT;
		}
	}

	return 0;
}

static bool __panthor_pm_is_resuming(struct panthor_device *ptdev)
{
	return (atomic_read(&ptdev->pm.state) ==
		PANTHOR_DEVICE_PM_STATE_SUSPENDED) &&
	       (atomic_read(&ptdev->pm.target) ==
		PANTHOR_DEVICE_PM_STATE_ACTIVE);
}

/**
 * panthor_pm_mark_no_resume_start - mark the start of PM 'no-resume' section
 * @ptdev: Panthor device pointer.
 *
 * Must be paired with panthor_pm_mark_no_resume_end() to unblock the resume
 * operation. Ideally the 'no-resume' section should be as minimal as possible
 * to avoid affecting PM operations.
 *
 * Return: 0 on success, -ETIMEDOUT if timed out waiting on PM transition.
 */
int panthor_pm_mark_no_resume_start(struct panthor_device *ptdev)
{
	KUNIT_STATIC_STUB_REDIRECT(panthor_pm_mark_no_resume_start, ptdev);
	int ret = 0;

	guard(mutex)(&ptdev->pm.state_lock);

	/* Wait for PM to complete resume if already in progress. */
	if (__panthor_pm_is_resuming(ptdev))
		ret = __panthor_pm_wait_transition_complete(ptdev);

	atomic_inc(&ptdev->pm.no_resume);

	return ret;
}

/**
 * panthor_pm_mark_no_resume_end - mark the end of PM 'no-resume' section
 * @ptdev: Panthor device pointer.
 */
void panthor_pm_mark_no_resume_end(struct panthor_device *ptdev)
{
	drm_WARN(&ptdev->base, atomic_dec_if_positive(&ptdev->pm.no_resume) < 0,
		 "Unbalanced NO_RESUME section termination");
}

/**
 * panthor_device_prepare - Prepare to suspend driver
 *
 * @dev: Device pointer
 *
 * Return: 0. Does not skip system suspend even if runtime suspended.
 */
int panthor_device_prepare(struct device *dev)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);

	panthor_perf_prepare(ptdev);

	if (pm_runtime_suspended(dev)) {
		trace_panthor_device_power_system_prepare_skipped(ptdev);
		return 1;
	}

	ptdev->pm.is_system_suspending = true;

	return 0;
}

/**
 * panthor_device_complete - Undo changes done by @panthor_device_prepare
 *
 * @dev: Device pointer
 */
void panthor_device_complete(struct device *dev)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);

	panthor_perf_complete(ptdev);

	ptdev->pm.is_system_suspending = false;
}

static inline void
panthor_device_set_pm_state(struct panthor_device *ptdev, enum panthor_device_pm_state state)
{
	atomic_set(&ptdev->pm.state, state);
	trace_panthor_device_power_state(ptdev, state);
}

static inline void
panthor_device_set_pm_target(struct panthor_device *ptdev, enum panthor_device_pm_state state)
{
	atomic_set(&ptdev->pm.target, state);
	trace_panthor_device_power_target(ptdev, state);
}

int panthor_device_runtime_suspend(struct device *dev)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	int ret = 0;

	trace_panthor_device_power_runtime_suspend_guard(ptdev);

	scoped_guard(mutex, &ptdev->pm.state_lock) {
		ret = __panthor_pm_wait_transition_complete(ptdev);
		if (ret)
			return ret;

		if (atomic_read(&ptdev->pm.state) == PANTHOR_DEVICE_PM_STATE_SUSPENDED)
			return 0;

		/*
		 * If PM runtime is disabled, we need to wait for
		 * dev->power.usage_count to fall below the
		 * usage count threshold.
		 */
		if (READ_ONCE(dev->power.runtime_status) != RPM_SUSPENDING) {
			/*
			 * preemptively release rpm reference held by the
			 * scheduler
			 */
			panthor_sched_pre_suspend(ptdev);
			__panthor_pm_runtime_wait_to_suspend(ptdev);
		}

		panthor_device_set_pm_target(ptdev, PANTHOR_DEVICE_PM_STATE_SUSPENDED);
	}

	ret = panthor_suspend(ptdev);
	if (ret < 0) {
		panthor_device_set_pm_target(ptdev, PANTHOR_DEVICE_PM_STATE_ACTIVE);
	} else {
		panthor_device_set_pm_state(ptdev, PANTHOR_DEVICE_PM_STATE_SUSPENDED);

		if (ret > 0)
			panthor_sched_immediate_tick(ptdev);
	}

	return ret < 0 ? ret : 0;
}

int panthor_device_suspend(struct device *dev)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	int ret = 0;

	trace_panthor_device_power_system_suspend_guard(ptdev);

	scoped_guard(mutex, &ptdev->pm.state_lock) {
		ret = __panthor_pm_wait_transition_complete(ptdev);
		if (ret)
			return ret;

		/* Ensure that the scheduler tick is stopped. */
		panthor_sched_disable_tick(ptdev);

		if (atomic_read(&ptdev->pm.state) == PANTHOR_DEVICE_PM_STATE_SUSPENDED)
			goto out_enable;

		panthor_device_set_pm_target(ptdev, PANTHOR_DEVICE_PM_STATE_SUSPENDED);
	}

	ret = panthor_suspend(ptdev);
	if (ret < 0)
		panthor_device_set_pm_target(ptdev, PANTHOR_DEVICE_PM_STATE_ACTIVE);
	else
		panthor_device_set_pm_state(ptdev, PANTHOR_DEVICE_PM_STATE_SUSPENDED);

out_enable:
	panthor_sched_enable_tick(ptdev);

	return ret < 0 ? ret : 0;
}

int panthor_device_runtime_idle(struct device *dev)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);

	trace_panthor_device_power_runtime_idle_guard(ptdev);

	if (dev->power.runtime_auto && ptdev->always_on) {
		ptdev->always_on = false;
		panthor_pwr_restore_core_mask(ptdev);
		trace_panthor_device_power_always_on_disabled(ptdev);
	}

	pm_runtime_mark_last_busy(dev);
	pm_runtime_autosuspend(dev);

	/* Do not call rpm_suspend immediately */
	return 1;
}

int panthor_device_runtime_resume(struct device *dev)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	int ret;

	trace_panthor_device_power_resume_guard(ptdev);

	scoped_guard(mutex, &ptdev->pm.state_lock) {
		ret = __panthor_pm_wait_can_resume(ptdev);
		if (ret)
			return ret;

		if (!dev->power.runtime_auto && !ptdev->always_on) {
			ptdev->always_on = true;
			trace_panthor_device_power_always_on_enabled(ptdev);
		}

		if (atomic_read(&ptdev->pm.state) == PANTHOR_DEVICE_PM_STATE_ACTIVE)
			return 0;

		panthor_device_set_pm_target(ptdev, PANTHOR_DEVICE_PM_STATE_ACTIVE);
	}

	ret = panthor_resume(ptdev);
	if (ret < 0)
		panthor_device_set_pm_target(ptdev, PANTHOR_DEVICE_PM_STATE_SUSPENDED);
	else
		panthor_device_set_pm_state(ptdev, PANTHOR_DEVICE_PM_STATE_ACTIVE);

	return ret;
}

int panthor_device_resume(struct device *dev)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);

	if (ptdev->base.dev->power.needs_force_resume) {
		pm_runtime_force_resume(dev);
		drm_info(&ptdev->base, "Forced resume done on System resume");
		return 0;
	}

	return panthor_device_runtime_resume(dev);
}

u64 panthor_file_get_id(struct panthor_file *pfile)
{
	return pfile->drm_file->client_id;
}

void panthor_device_print(struct panthor_device *ptdev, const char *fmt, ...)
{
	va_list ap;

	mutex_lock(&ptdev->printer_lock);

	va_start(ap, fmt);
	drm_vprintf(&ptdev->printer, fmt, &ap);
	va_end(ap);

	mutex_unlock(&ptdev->printer_lock);
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/mocks/panthor_mock_device.c"
#include "tests/mocks/panthor_mock_dev_printk.c"
#include "tests/panthor_source_id.c"
#include "tests/panthor_mem_group.c"
#endif
