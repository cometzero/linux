// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2018 Marty E. Plummer <hanetzer@startmail.com> */
/* Copyright 2019 Linaro, Ltd., Rob Herring <robh@kernel.org> */
/* Copyright 2019 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/mutex.h>
#include <linux/time_namespace.h>

#include <kunit/static_stub.h>

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>

#include "panthor_device.h"
#include "panthor_sched.h"
#include "panthor_fw.h"
#include "panthor_gpu.h"
#include "panthor_hw.h"
#include "panthor_props.h"
#include "panthor_regs.h"
#include "panthor_trace.h"

#ifdef CONFIG_DRM_PANTHOR_GPU_FLUSH_PA_RANGE_TIMEOUT_US
#define GPU_FLUSH_PA_RANGE_TIMEOUT_US CONFIG_DRM_PANTHOR_GPU_FLUSH_PA_RANGE_TIMEOUT_US
#else
#define GPU_FLUSH_PA_RANGE_TIMEOUT_US 100000
#endif

/**
 * struct panthor_gpu - GPU block management data.
 */
struct panthor_gpu {
	/** @irq: GPU irq. */
	struct panthor_irq irq;

	/** @reqs_lock: Lock protecting access to pending_reqs. */
	spinlock_t reqs_lock;

	/** @cache_flush_lock: Lock to serialize cache flushes */
	struct mutex cache_flush_lock;

	/** @pending_reqs: Pending GPU requests. */
	u32 pending_reqs;

	/** @reqs_acked: GPU request wait queue. */
	wait_queue_head_t reqs_acked;

	/** @db_mirror_enabled: true if DOORBELL_MIRROR is enabled */
	bool db_mirror_enabled;
};

static u32 panthor_gpu_get_irq_mask(struct panthor_device *ptdev)
{
	u32 mask = GPU_IRQ_FAULT | GPU_IRQ_PROTM_FAULT |
		   GPU_IRQ_CLEAN_CACHES_COMPLETED | GPU_IRQ_MCU_STATUS_CHANGED;

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_YIELD))
		mask |= GPU_YIELD_INTERRUPTS_MASK;
	else
		mask |= GPU_IRQ_RESET_COMPLETED;

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_SOI)) {
		if (ptdev->gpu->db_mirror_enabled)
			mask |= GPU_IRQ_DOORBELL_MIRROR;
	}

	return mask;
}

void panthor_gpu_coherency_set(struct panthor_device *ptdev)
{
	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER))
		gpu_write(ptdev, GPU_COHERENCY_PROTOCOL,
			ptdev->gpu_info.selected_coherency);
}

static inline void panthor_gpu_irq_enable_events(struct panthor_irq *pirq, u32 mask)
{
	struct panthor_device *ptdev = pirq->ptdev;

	guard(spinlock_irqsave)(&pirq->mask_lock);
	pirq->mask |= mask;

	/* The only situation where we need to write the new mask is if the IRQ is active.
	 * If it's being processed, the mask will be restored for us in _irq_threaded_handler()
	 * on the PROCESSING -> ACTIVE transition.
	 * If the IRQ is suspended/suspending, the mask is restored at resume time.
	 */
	if (atomic_read(&pirq->state) == PANTHOR_IRQ_STATE_ACTIVE)
		gpu_write(pirq->ptdev, GPU_IRQ_REG(ptdev, GPU_INT_MASK), pirq->mask);
}

static inline void panthor_gpu_irq_disable_events(struct panthor_irq *pirq, u32 mask)
{
	struct panthor_device *ptdev = pirq->ptdev;

	guard(spinlock_irqsave)(&pirq->mask_lock);
	pirq->mask &= ~mask;

	/* The only situation where we need to write the new mask is if the IRQ is active.
	 * If it's being processed, the mask will be restored for us in _irq_threaded_handler()
	 * on the PROCESSING -> ACTIVE transition.
	 * If the IRQ is suspended/suspending, the mask is restored at resume time.
	 */
	if (atomic_read(&pirq->state) == PANTHOR_IRQ_STATE_ACTIVE)
		gpu_write(pirq->ptdev, GPU_IRQ_REG(ptdev, GPU_INT_MASK), pirq->mask);
}

static void panthor_gpu_irq_clear(struct panthor_device *ptdev, u32 status)
{
	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_YIELD)) {
		const u32 yield_bits = status & GPU_YIELD_INTERRUPTS_MASK;

		if (yield_bits) {
			/*
			 * YIELD_NOW and YIELD_IDLE cannot be cleared and
			 * should be masked out once handled to prevent the IRQ
			 * from triggering again. This will be re-enabled on
			 * panthor_gpu_resume.
			 */
			panthor_gpu_irq_disable_events(&ptdev->gpu->irq, yield_bits);

			status &= ~yield_bits;
		}
	}

	/* DOORBELL_MIRROR can't be cleared manually */
	status &= ~GPU_IRQ_DOORBELL_MIRROR;

	gpu_write(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_CLEAR), status);
}

static void panthor_gpu_irq_handler(struct panthor_device *ptdev, u32 status)
{
	trace_panthor_device_generic_state(ptdev, "irq", "handling");
	if (status & GPU_IRQ_FAULT) {
		u32 fault_status = gpu_read(ptdev, GPU_CTRL_REG(ptdev, GPU_FAULT_STATUS));
		const u32 exception_type = fault_status & 0xFF;
		const bool valid_data =
			!panthor_hw_has_issue(ptdev, PANTHOR_HW_ISSUE_3973992) ||
			(exception_type == GPU_FAULT_STATUS_EXCEPTION_GPU_BUS_FAULT);
		u32 access_type = 0;
		bool address_valid = false;
		bool jasid_valid = false;
		u32 jasid = 0;
		u32 source_id = 0;
		char address_str[32];
		char jasid_str[32];

		/* Do not process shareability or cacheability faults as the data
		 * reported in the fault registers might be invalid.
		 */
		if (valid_data) {
			access_type = fault_status & AS_FAULTSTATUS_ACCESS_TYPE_MASK;
			address_valid = (fault_status >> 10) & 0x1;
			jasid_valid = (fault_status >> 11) & 0x1;
			jasid = (fault_status >> 12) & 0xf;
			source_id = fault_status >> 16;
		} else {
			fault_status &= GPU_FAULT_STATUS_EXCEPTION_MASK;
		}

		if (address_valid) {
			u64 address = gpu_read64(ptdev, GPU_CTRL_REG(ptdev, GPU_FAULT_ADDR));

			snprintf(address_str, sizeof(address_str), " at 0x%pK", (void *)address);
		} else {
			address_str[0] = 0;
		}

		if (jasid_valid)
			snprintf(jasid_str, sizeof(jasid_str), " JASID 0x%x", jasid);
		else
			jasid_str[0] = 0;

		drm_warn(&ptdev->base, "GPU Fault 0x%08x%s%s\n"
			 "exception type 0x%X: %s\n"
			 "access type 0x%X: %s\n"
			 "source id 0x%X\n",
			 fault_status, address_str, jasid_str,
			 exception_type, panthor_exception_name(ptdev, exception_type),
			 access_type >> AS_FAULTSTATUS_ACCESS_TYPE_SHIFT,
			 panthor_access_type_name(ptdev, access_type),
			 source_id);

		if (valid_data)
			ptdev->hw->ops.fault_source_show(ptdev, source_id, access_type);

		panthor_mmu_report_gpu_fault(ptdev, fault_status);

		gpu_write(ptdev, GPU_CTRL_REG(ptdev, GPU_CMD), GPU_CLEAR_FAULT);
	}

	if (status & GPU_IRQ_PROTM_FAULT) {
		drm_warn(&ptdev->base, "GPU Fault in protected mode\n");
		panthor_gpu_disable_protm_fault_interrupt(ptdev);
		panthor_device_schedule_reset(ptdev);
	}

	if (status & GPU_IRQ_MCU_STATUS_CHANGED)
		panthor_fw_mcu_status_changed(ptdev);

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED)) {
		if (status & GPU_IRQ_DOORBELL_MIRROR) {
			trace_panthor_device_generic_state(ptdev, "irq", "DB_MIRROR");
			if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_SOI))
				panthor_sched_handle_db_mirror_irq(ptdev);
			else
				drm_WARN_ON(&ptdev->base,
				"DB_MIRROR triggered on SOI-unspported GPUs");
		}

		if (status & GPU_YIELD_INTERRUPTS_MASK) {
			trace_panthor_device_generic_state(ptdev, "irq", "YIELD");
			if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_SOI))
				panthor_sched_handle_yield_irq(ptdev, status);
		}
	}

	spin_lock(&ptdev->gpu->reqs_lock);
	panthor_gpu_irq_clear(ptdev, status);
	if (status & ptdev->gpu->pending_reqs) {
		ptdev->gpu->pending_reqs &= ~status;
		wake_up_all(&ptdev->gpu->reqs_acked);
	}
	spin_unlock(&ptdev->gpu->reqs_lock);

	trace_panthor_device_generic_state(ptdev, "irq", "none");
}

static irqreturn_t panthor_gpu_irq_raw_handler(int irq, void *data)
{
	struct panthor_irq *pirq = data;
	struct panthor_device *ptdev = pirq->ptdev;
	enum panthor_irq_state old_state;

	guard(spinlock_irqsave)(&pirq->mask_lock);
	if (atomic_read(&pirq->state) == PANTHOR_IRQ_STATE_SUSPENDED)
		return IRQ_NONE;
	if (!panthor_has_gpu_access(ptdev))
		return IRQ_NONE;
	if (!gpu_read(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_STAT)))
		return IRQ_NONE;

	old_state = atomic_cmpxchg(&pirq->state,
			PANTHOR_IRQ_STATE_ACTIVE,
			PANTHOR_IRQ_STATE_PROCESSING);
	if (old_state != PANTHOR_IRQ_STATE_ACTIVE)
		return IRQ_NONE;
	gpu_write(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_MASK), 0);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t panthor_gpu_irq_threaded_handler(int irq, void *data)
{
	struct panthor_irq *pirq = data;
	struct panthor_device *ptdev = pirq->ptdev;
	irqreturn_t ret = IRQ_NONE;

	while (true) {
		u32 status = gpu_read(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_RAWSTAT)) & pirq->mask;

		if (!status)
			break;

		panthor_gpu_irq_handler(ptdev, status);
		ret = IRQ_HANDLED;
	}

	scoped_guard(spinlock_irqsave, &pirq->mask_lock) {
		enum panthor_irq_state old_state;

		old_state = atomic_cmpxchg(&pirq->state,
					PANTHOR_IRQ_STATE_PROCESSING,
					PANTHOR_IRQ_STATE_ACTIVE);
		if (old_state == PANTHOR_IRQ_STATE_PROCESSING)
			gpu_write(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_MASK), pirq->mask);
	}

	return ret;
}

static inline void panthor_gpu_irq_suspend(struct panthor_irq *pirq)
{
	struct panthor_device *ptdev = pirq->ptdev;

	scoped_guard(spinlock_irqsave, &pirq->mask_lock) {
		atomic_set(&pirq->state, PANTHOR_IRQ_STATE_SUSPENDING);
		if (panthor_has_gpu_access(ptdev))
			gpu_write(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_MASK), 0);
	}
	synchronize_irq(pirq->irq);
	scoped_guard(spinlock_irqsave, &pirq->mask_lock)
		atomic_set(&pirq->state, PANTHOR_IRQ_STATE_SUSPENDED);
}

static inline void panthor_gpu_irq_resume(struct panthor_irq *pirq)
{
	struct panthor_device *ptdev = pirq->ptdev;

	guard(spinlock_irqsave)(&pirq->mask_lock);

	atomic_set(&pirq->state, PANTHOR_IRQ_STATE_ACTIVE);
	/* YIELD interrupts can't be cleared and need to be enabled on resume.
	 * Once occurred they will be masked out after they are handled
	 * by irq handler.
	 */
	panthor_gpu_irq_clear(ptdev, pirq->mask & ~GPU_YIELD_INTERRUPTS_MASK);
	gpu_write(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_MASK), pirq->mask);
}

static int panthor_request_gpu_irq(struct panthor_device *ptdev,
					      struct panthor_irq *pirq,
					      int irq, u32 mask)
{
	int ret;

	pirq->ptdev = ptdev;
	pirq->irq = irq;
	pirq->mask = mask;
	spin_lock_init(&pirq->mask_lock);

	ret = devm_request_threaded_irq(ptdev->base.dev, irq,
					 panthor_gpu_irq_raw_handler,
					 panthor_gpu_irq_threaded_handler,
					 IRQF_SHARED, KBUILD_MODNAME "-gpu",
					 pirq);

	panthor_gpu_irq_resume(pirq);

	return ret;
}

/**
 * panthor_gpu_unplug() - Called when the GPU is unplugged.
 * @ptdev: Device to unplug.
 */
void panthor_gpu_unplug(struct panthor_device *ptdev)
{
	unsigned long flags;

	/* Make sure the IRQ handler is not running after that point. */
	if (!IS_ENABLED(CONFIG_PM) || pm_runtime_active(ptdev->base.dev))
		panthor_gpu_irq_suspend(&ptdev->gpu->irq);

	/* Wake-up all waiters. */
	spin_lock_irqsave(&ptdev->gpu->reqs_lock, flags);
	ptdev->gpu->pending_reqs = 0;
	wake_up_all(&ptdev->gpu->reqs_acked);
	spin_unlock_irqrestore(&ptdev->gpu->reqs_lock, flags);
}

/**
 * panthor_gpu_init() - Initialize the GPU block
 * @ptdev: Device.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_gpu_init(struct panthor_device *ptdev)
{
	struct panthor_gpu *gpu;
	int ret, irq;

	gpu = drmm_kzalloc(&ptdev->base, sizeof(*gpu), GFP_KERNEL);
	if (!gpu)
		return -ENOMEM;

	spin_lock_init(&gpu->reqs_lock);
	mutex_init(&gpu->cache_flush_lock);
	init_waitqueue_head(&gpu->reqs_acked);
	ptdev->gpu = gpu;

	dma_set_max_seg_size(ptdev->base.dev, UINT_MAX);
	ret = dma_set_mask_and_coherent(ptdev->base.dev,
					DMA_BIT_MASK(ptdev->props->mmu_pa_bits));
	if (ret)
		return ret;

	irq = platform_get_irq_byname(to_platform_device(ptdev->base.dev),
				      ptdev->hw->map.gpu_irq.name);
	if (irq < 0)
		return irq;

	ret = panthor_request_gpu_irq(ptdev, &ptdev->gpu->irq, irq,
				      panthor_gpu_get_irq_mask(ptdev));
	if (ret)
		return ret;

	return 0;
}

/**
 * panthor_gpu_block_power_off() - Power-off a specific block of the GPU
 * @ptdev: Device.
 * @blk_name: Block name.
 * @pwroff_reg: Power-off register for this block.
 * @pwrtrans_reg: Power transition register for this block.
 * @mask: Sub-elements to power-off.
 * @timeout_us: Timeout in microseconds.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_gpu_block_power_off(struct panthor_device *ptdev,
				const char *blk_name,
				u32 pwroff_reg, u32 pwrtrans_reg,
				u64 mask, u32 timeout_us)
{
	u64 val;
	int ret;

	ret = gpu_read64_relaxed_poll_timeout(ptdev, pwrtrans_reg, val,
					      !(mask & val), 100, timeout_us);
	if (ret) {
		drm_err(&ptdev->base,
			"timeout waiting on %s:%llx power transition", blk_name,
			mask);
		return ret;
	}

	if (mask)
		gpu_write64(ptdev, pwroff_reg, mask);

	ret = gpu_read64_relaxed_poll_timeout(ptdev, pwrtrans_reg, val,
					      !(mask & val), 100, timeout_us);
	if (ret) {
		drm_err(&ptdev->base,
			"timeout waiting on %s:%llx power transition", blk_name,
			mask);
		return ret;
	}

	return 0;
}

/**
 * panthor_gpu_block_power_on() - Power-on a specific block of the GPU
 * @ptdev: Device.
 * @blk_name: Block name.
 * @pwron_reg: Power-on register for this block.
 * @pwrtrans_reg: Power transition register for this block.
 * @rdy_reg: Power transition ready register.
 * @mask: Sub-elements to power-on.
 * @timeout_us: Timeout in microseconds.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_gpu_block_power_on(struct panthor_device *ptdev,
			       const char *blk_name,
			       u32 pwron_reg, u32 pwrtrans_reg,
			       u32 rdy_reg, u64 mask, u32 timeout_us)
{
	u64 val;
	int ret;

	ret = gpu_read64_relaxed_poll_timeout(ptdev, pwrtrans_reg, val,
					      !(mask & val), 100, timeout_us);
	if (ret) {
		drm_err(&ptdev->base, "timeout waiting on %s:%llx power transition",
			blk_name, mask);
		return ret;
	}

	if (mask)
		gpu_write64(ptdev, pwron_reg, mask);

	ret = gpu_read64_relaxed_poll_timeout(
		ptdev, rdy_reg, val, (mask & val) == mask, 100, timeout_us);
	if (ret) {
		drm_err(&ptdev->base, "timeout waiting on %s:%llx readiness",
			blk_name, mask);
		return ret;
	}

	return 0;
}

int panthor_gpu_l2_power_off(struct panthor_device *ptdev)
{
	trace_panthor_device_l2_power_off_guard(ptdev);
	return panthor_gpu_power_off(ptdev, L2, ptdev->gpu_info.l2_present,
				     20000);
}

/**
 * panthor_gpu_l2_power_on() - Power-on the L2-cache
 * @ptdev: Device.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_gpu_l2_power_on(struct panthor_device *ptdev)
{
	trace_panthor_device_l2_power_on_guard(ptdev);
	if (ptdev->gpu_info.l2_present != 1) {
		/*
		 * Only support one core group now.
		 * ~(l2_present - 1) unsets all bits in l2_present except
		 * the bottom bit. (l2_present - 2) has all the bits in
		 * the first core group set. AND them together to generate
		 * a mask of cores in the first core group.
		 */
		u64 core_mask = ~(ptdev->gpu_info.l2_present - 1) &
				(ptdev->gpu_info.l2_present - 2);
		drm_info_once(&ptdev->base, "using only 1st core group (%lu cores from %lu)\n",
			      hweight64(core_mask),
			      hweight64(panthor_hw_get_shader_present(ptdev)));
	}

	/* Set the desired coherency mode before the power up of L2 */
	panthor_gpu_coherency_set(ptdev);

	return panthor_gpu_power_on(ptdev, L2, 1, 20000);
}

static bool panthor_gpu_flush_caches_completed(struct panthor_device *ptdev)
{
	return !(ptdev->gpu->pending_reqs & GPU_IRQ_CLEAN_CACHES_COMPLETED)
					|| !panthor_has_gpu_access(ptdev);
}

/**
 * panthor_gpu_flush_caches() - Flush caches
 * @ptdev: Device.
 * @l2: L2 flush type.
 * @lsc: LSC flush type.
 * @other: Other flush type.
 *
 * If access window has been already closed cache maintenance must
 * have been done. In this case return early as success.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_gpu_flush_caches(struct panthor_device *ptdev, u32 l2, u32 lsc,
			     u32 other)
{
	KUNIT_STATIC_STUB_REDIRECT(panthor_gpu_flush_caches, ptdev, l2, lsc, other);
	int res;
	long remaining;
	unsigned long flags;
	u32 status;

	if (!panthor_has_gpu_access(ptdev))
		return 0;

	guard(mutex)(&ptdev->gpu->cache_flush_lock);

	spin_lock_irqsave(&ptdev->gpu->reqs_lock, flags);
	drm_WARN_ON(&ptdev->base,
		    ptdev->gpu->pending_reqs & GPU_IRQ_CLEAN_CACHES_COMPLETED);
	drm_WARN_ON(&ptdev->base,
		    gpu_read(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_RAWSTAT)) &
			    GPU_IRQ_CLEAN_CACHES_COMPLETED);

	panthor_gpu_irq_disable_events(&ptdev->gpu->irq, GPU_IRQ_CLEAN_CACHES_COMPLETED);

	gpu_write(ptdev, GPU_CTRL_REG(ptdev, GPU_CMD),
		  GPU_FLUSH_CACHES(l2, lsc, other));

	res = gpu_read_poll_timeout_atomic(
		ptdev, GPU_IRQ_REG(ptdev, GPU_INT_RAWSTAT), status,
		(status & GPU_IRQ_CLEAN_CACHES_COMPLETED) || !panthor_has_gpu_access(ptdev),
		10, 4000);
	if (res == 0) {
		gpu_write(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_CLEAR),
			  GPU_IRQ_CLEAN_CACHES_COMPLETED);
		spin_unlock_irqrestore(&ptdev->gpu->reqs_lock, flags);
		return 0;
	}

	ptdev->gpu->pending_reqs |= GPU_IRQ_CLEAN_CACHES_COMPLETED;
	panthor_gpu_irq_enable_events(&ptdev->gpu->irq, GPU_IRQ_CLEAN_CACHES_COMPLETED);
	spin_unlock_irqrestore(&ptdev->gpu->reqs_lock, flags);

	remaining =
		wait_event_timeout(ptdev->gpu->reqs_acked,
				   panthor_gpu_flush_caches_completed(ptdev),
				   msecs_to_jiffies(1000));

	guard(spinlock_irqsave)(&ptdev->gpu->reqs_lock);
	if (!panthor_has_gpu_access(ptdev))
		ptdev->gpu->pending_reqs &= ~GPU_IRQ_CLEAN_CACHES_COMPLETED;

	if (remaining)
		return 0;

	if (!panthor_gpu_flush_caches_completed(ptdev) &&
	    !(gpu_read(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_RAWSTAT)) &
	      GPU_IRQ_CLEAN_CACHES_COMPLETED)) {
		drm_err(&ptdev->base, "Flush caches timeout");
		res = -ETIMEDOUT;
	} else
		res = 0;

	ptdev->gpu->pending_reqs &= ~GPU_IRQ_CLEAN_CACHES_COMPLETED;
	return res;
}

int panthor_gpu_pa_range_flush_caches(struct panthor_device *ptdev,
				      u64 phys, u32 nr_bytes,
				      u32 mode, bool l2, bool lsc, bool other)
{
	int ret = 0;
	u32 val;
	unsigned long flags;

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_CTRL_CACHE_FLUSH_PA_RANGE)) {
		drm_warn_once(&ptdev->base, "PA_RANGE flush caches not supported");
		return -EOPNOTSUPP;
	}

	guard(mutex)(&ptdev->pm.mmio_lock);

	/* If MMIO access is disabled, then return early as caches would already have
	 * been flushed before the MMIO access got disabled.
	 */
	if (!ptdev->pm.mmio_access_allowed)
		return 0;

	spin_lock_irqsave(&ptdev->gpu->reqs_lock, flags);
	gpu_write(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_CLEAR), GPU_IRQ_FLUSH_PA_RANGE_COMPLETED);
	gpu_write64(ptdev, GPU_CTRL_REG(ptdev, GPU_CMD_ARG0), phys);
	gpu_write64(ptdev, GPU_CTRL_REG(ptdev, GPU_CMD_ARG1), phys + nr_bytes - 1);
	gpu_write(ptdev, GPU_CTRL_REG(ptdev, GPU_CMD),
		  GPU_FLUSH_CACHES_PA_RANGE(l2, lsc, other, mode));
	ret = gpu_read_poll_timeout_atomic(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_RAWSTAT), val,
				(val & GPU_IRQ_FLUSH_PA_RANGE_COMPLETED) ||
				!panthor_has_gpu_access(ptdev),
				10, GPU_FLUSH_PA_RANGE_TIMEOUT_US);
	spin_unlock_irqrestore(&ptdev->gpu->reqs_lock, flags);

	if (ret) {
		panthor_device_schedule_reset(ptdev);
		drm_err(&ptdev->base, "PA_RANGE flush caches timeout");
	}

	return ret;
}

static bool reset_completed(struct panthor_device *ptdev)
{
	return (ptdev->gpu->pending_reqs & GPU_IRQ_RESET_COMPLETED) == 0;
}

void panthor_gpu_enable_protm_fault_irq_locked(struct panthor_device *ptdev)
{
	lockdep_assert_held(&ptdev->gpu->reqs_lock);
	/** Re-enable the protm_irq_fault when reset is complete */
	ptdev->gpu->irq.mask |= GPU_IRQ_PROTM_FAULT;
}

void panthor_gpu_enable_protm_fault_irq(struct panthor_device *ptdev)
{
	guard(spinlock_irqsave)(&ptdev->gpu->reqs_lock);
	panthor_gpu_enable_protm_fault_irq_locked(ptdev);
}

/**
 * panthor_gpu_soft_reset() - Issue a soft-reset
 * @ptdev: Device.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
int panthor_gpu_soft_reset(struct panthor_device *ptdev)
{
	bool timedout = false;
	unsigned long flags;

	trace_panthor_device_gpu_soft_reset_guard(ptdev);

	spin_lock_irqsave(&ptdev->gpu->reqs_lock, flags);
	/** Re-enable the protm_irq_fault when reset is complete */
	panthor_gpu_enable_protm_fault_irq_locked(ptdev);
	if (!drm_WARN_ON(&ptdev->base, !reset_completed(ptdev))) {
		ptdev->gpu->pending_reqs |= GPU_IRQ_RESET_COMPLETED;
		gpu_write(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_CLEAR), GPU_IRQ_RESET_COMPLETED);
		gpu_write(ptdev, GPU_CTRL_REG(ptdev, GPU_CMD), GPU_SOFT_RESET);
	}
	spin_unlock_irqrestore(&ptdev->gpu->reqs_lock, flags);

	if (!wait_event_timeout(ptdev->gpu->reqs_acked, reset_completed(ptdev),
				msecs_to_jiffies(100))) {
		spin_lock_irqsave(&ptdev->gpu->reqs_lock, flags);
		if (!reset_completed(ptdev) &&
		    !(gpu_read(ptdev, GPU_IRQ_REG(ptdev, GPU_INT_RAWSTAT)) &
		      GPU_IRQ_RESET_COMPLETED))
			timedout = true;
		else
			ptdev->gpu->pending_reqs &= ~GPU_IRQ_RESET_COMPLETED;
		spin_unlock_irqrestore(&ptdev->gpu->reqs_lock, flags);
	}

	if (timedout) {
		trace_panthor_device_gpu_soft_reset_timedout(ptdev);
		drm_err(&ptdev->base, "Soft reset timeout");
		return -ETIMEDOUT;
	}

	ptdev->gpu->pending_reqs = 0;
	return 0;
}

/**
 * panthor_gpu_suspend() - Suspend the GPU block.
 * @ptdev: Device.
 *
 * Suspend the GPU irq. This should be called last in the suspend procedure,
 * after all other blocks have been suspended.
 */
void panthor_gpu_suspend(struct panthor_device *ptdev)
{
	ptdev->hw->ops.l2_power_off(ptdev);
	panthor_gpu_irq_suspend(&ptdev->gpu->irq);
	trace_panthor_device_power_gpu_suspended(ptdev);
}

/**
 * panthor_gpu_resume() - Resume the GPU block.
 * @ptdev: Device.
 *
 * Resume the IRQ handler and power-on the L2-cache.
 * The FW takes care of powering the other blocks.
 */
void panthor_gpu_resume(struct panthor_device *ptdev)
{
	panthor_gpu_irq_enable_events(&ptdev->gpu->irq, GPU_YIELD_INTERRUPTS_MASK);
	panthor_gpu_irq_resume(&ptdev->gpu->irq);
	ptdev->hw->ops.l2_power_on(ptdev);
	trace_panthor_device_power_gpu_resumed(ptdev);
}

/**
 * panthor_gpu_read_timestamp() - Read the timestamp register.
 * @ptdev: Device.
 *
 * Return: The GPU timestamp value.
 */
u64 panthor_gpu_read_timestamp(struct panthor_device *ptdev)
{
	return gpu_read64_counter(ptdev, GPU_CTRL_REG(ptdev, GPU_TIMESTAMP));
}

void panthor_read_timestamps(struct panthor_device *ptdev, struct timespec64 *cpu_ts, u64 *gpu_ts)
{
	unsigned long flags;

	preempt_disable();
	local_irq_save(flags);
	ktime_get_raw_ts64(cpu_ts);
	*gpu_ts = panthor_gpu_read_timestamp(ptdev);
	local_irq_restore(flags);
	preempt_enable();
}

/**
 * panthor_gpu_read_cycle_count() - Read the cycle_count register.
 * @ptdev: Device.
 *
 * Return: The GPU cycle count value.
 */
u64 panthor_gpu_read_cycle_count(struct panthor_device *ptdev)
{
	return gpu_read64_counter(ptdev, GPU_CTRL_REG(ptdev, GPU_CYCLE_COUNT));
}

/**
 * panthor_gpu_read_timestamp_offset() - Read the timestamp offset register.
 * @ptdev: Device.
 *
 * Return: The GPU timestamp offset value.
 */
u64 panthor_gpu_read_timestamp_offset(struct panthor_device *ptdev)
{
	return gpu_read64(ptdev, GPU_CTRL_REG(ptdev, GPU_TIMESTAMP_OFFSET));
}

static void update_timestamp_offset(struct panthor_device *ptdev, u64 val)
{
	u64 gpu_time, tmp;

	gpu_write64(ptdev, GPU_CTRL_REG(ptdev, GPU_TIMESTAMP_OFFSET), val);

	/* wait for the offset to be applied */
	gpu_time = panthor_gpu_read_timestamp(ptdev);
	read_poll_timeout(panthor_gpu_read_timestamp, tmp,
		tmp != gpu_time || !panthor_has_gpu_access(ptdev),
		1, 0, false, ptdev);
}

void panthor_update_timestamp_offset(struct panthor_device *ptdev)
{
	struct timespec64 cpu_ts;
	u64 cpu_ticks, gpu_ticks;

	update_timestamp_offset(ptdev, 0);

	panthor_read_timestamps(ptdev, &cpu_ts, &gpu_ticks);

	cpu_ticks = panthor_cpu_to_gpu_time(ptdev, timespec64_to_ns(&cpu_ts));

	update_timestamp_offset(ptdev, cpu_ticks - gpu_ticks);
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST) && IS_ENABLED(CONFIG_DRM_PANTHOR_FW_SCHED)
#include "tests/panthor_gpu.c"
#endif

bool panthor_gpu_db_disabled(struct panthor_device *ptdev)
{
	if (!panthor_has_gpu_access(ptdev))
		return true;

	return gpu_read(ptdev, MCU_CTRL_REG(ptdev, MCU_CONTROL)) & MCU_CONTROL_DOORBELL_DISABLE;
}

void panthor_gpu_enable_db(struct panthor_device *ptdev)
{
	u32 val = gpu_read(ptdev, MCU_CTRL_REG(ptdev, MCU_CONTROL));

	val &= ~MCU_CONTROL_DOORBELL_DISABLE;
	gpu_write(ptdev, MCU_CTRL_REG(ptdev, MCU_CONTROL), val);
}

bool panthor_gpu_db_mirror_enabled(struct panthor_device *ptdev)
{
	return ptdev->gpu->db_mirror_enabled;
}

void panthor_gpu_clear_db_mirror_enabled(struct panthor_device *ptdev)
{
	ptdev->gpu->db_mirror_enabled = false;
}

void panthor_gpu_enable_db_mirror_interrupt(struct panthor_device *ptdev)
{
	if (!panthor_has_gpu_access(ptdev))
		return;

	scoped_guard(spinlock_irqsave, &ptdev->gpu->reqs_lock) {
		if (ptdev->gpu->db_mirror_enabled)
			return;
		panthor_gpu_irq_enable_events(&ptdev->gpu->irq, GPU_IRQ_DOORBELL_MIRROR);
		trace_panthor_device_generic_state(ptdev, "gpu", "enable_db_mirror");
		ptdev->gpu->db_mirror_enabled = true;
	}
}

void panthor_gpu_disable_db_mirror_interrupt(struct panthor_device *ptdev)
{
	scoped_guard(spinlock_irqsave, &ptdev->gpu->reqs_lock) {
		if (!ptdev->gpu->db_mirror_enabled)
			return;

		panthor_gpu_irq_disable_events(&ptdev->gpu->irq, GPU_IRQ_DOORBELL_MIRROR);
		trace_panthor_device_generic_state(ptdev, "gpu", "disable_db_mirror");
		ptdev->gpu->db_mirror_enabled = false;
	}
}

void panthor_gpu_disable_protm_fault_interrupt(struct panthor_device *ptdev)
{
	scoped_guard(spinlock_irqsave, &ptdev->gpu->reqs_lock)
		ptdev->gpu->irq.mask &= ~GPU_IRQ_PROTM_FAULT;
}
