// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2024 ARM Limited. All rights reserved. */

#include <linux/debugfs.h>
#include <linux/platform_device.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/wait.h>

#include <kunit/static_stub.h>

#include <drm/drm_drv.h>
#include <drm/drm_managed.h>

#include "panthor_device.h"
#include "panthor_gpu.h"
#include "panthor_hw.h"
#include "panthor_perf.h"
#include "panthor_props.h"
#include "panthor_pwr.h"
#include "panthor_regs.h"
#include "panthor_sched.h"
#include "panthor_trace_defs.h"

#define PWR_INTERRUPTS_MASK \
	(PWR_IRQ_POWER_CHANGED_SINGLE | \
	 PWR_IRQ_POWER_CHANGED_ALL | \
	 PWR_IRQ_DELEGATION_CHANGED | \
	 PWR_IRQ_RESET_COMPLETED | \
	 PWR_IRQ_RETRACT_COMPLETED | \
	 PWR_IRQ_INSPECT_COMPLETED | \
	 PWR_IRQ_COMMAND_NOT_ALLOWED | \
	 PWR_IRQ_COMMAND_INVALID)

#define PWR_ERROR_INTERRUPTS_MASK \
	(PWR_IRQ_COMMAND_NOT_ALLOWED | \
	 PWR_IRQ_COMMAND_INVALID)

#define PWR_ALL_CORES_MASK		GENMASK(63, 0)
#ifdef CONFIG_DRM_PANTHOR_PWR_TRANSITION_TIMEOUT_US
#define PWR_TRANSITION_TIMEOUT_US	CONFIG_DRM_PANTHOR_PWR_TRANSITION_TIMEOUT_US
#else
#define PWR_TRANSITION_TIMEOUT_US	2000000
#endif
#ifdef CONFIG_DRM_PANTHOR_PWR_RETRACT_TIMEOUT_US
#define PWR_RETRACT_TIMEOUT_US		CONFIG_DRM_PANTHOR_PWR_RETRACT_TIMEOUT_US
#else
#define PWR_RETRACT_TIMEOUT_US		2000
#endif
#ifdef CONFIG_DRM_PANTHOR_PWR_RESET_TIMEOUT_MS
#define PWR_RESET_TIMEOUT_MS		CONFIG_DRM_PANTHOR_PWR_RESET_TIMEOUT_MS
#else
#define PWR_RESET_TIMEOUT_MS		500
#endif
#ifdef CONFIG_DRM_PANTHOR_PWR_INSPECT_TIMEOUT_US
#define PWR_INSPECT_TIMEOUT_US		CONFIG_DRM_PANTHOR_PWR_INSPECT_TIMEOUT_US
#else
#define PWR_INSPECT_TIMEOUT_US		1
#endif
#define PWR_DOMAIN_NBITS		16

#define POWER_REG_POLL_DELAY_US 1

/**
 * struct panthor_pwr - PWR_CONTROL block management data.
 */
struct panthor_pwr {
	/** @irq: PWR irq. */
	struct panthor_irq irq;

	/** @reqs_lock: Lock protecting access to pending_reqs. */
	spinlock_t reqs_lock;

	/** @pending_reqs: Pending PWR requests. */
	u32 pending_reqs;

	/** @reqs_acked: PWR request wait queue. */
	wait_queue_head_t reqs_acked;

	/** @shader_core_mask: Mask used to control shader cores power. */
	u64 shader_core_mask;

	/** @neural_core_mask: Mask used to control neural cores power. */
	u64 neural_core_mask;

	/** @core_mask_lock: Lock protecting access to core_mask. */
	spinlock_t core_mask_lock;
};

static void print_error_irq(struct panthor_device *ptdev, u32 status)
{
	if (status & PWR_IRQ_COMMAND_NOT_ALLOWED)
		drm_err(&ptdev->base, "PWR_IRQ: COMMAND_NOT_ALLOWED");
	if (status & PWR_IRQ_COMMAND_INVALID)
		drm_err(&ptdev->base, "PWR_IRQ: COMMAND_INVALID");
}

static void panthor_pwr_irq_handler(struct panthor_device *ptdev, u32 status)
{
	spin_lock(&ptdev->pwr->reqs_lock);
	gpu_write(ptdev, PWR_CTRL_REG(ptdev, PWR_INT_CLEAR), status);
	if (unlikely(status & PWR_ERROR_INTERRUPTS_MASK))
		print_error_irq(ptdev, status);
	if (status & ptdev->pwr->pending_reqs) {
		ptdev->pwr->pending_reqs &= ~status;
		wake_up_all(&ptdev->pwr->reqs_acked);
	}
	spin_unlock(&ptdev->pwr->reqs_lock);
}
PANTHOR_IRQ_HANDLER(pwr, PWR, panthor_pwr_irq_handler);

static u64 panthor_pwr_read_status(struct panthor_device *ptdev)
{
	return gpu_read64(ptdev, PWR_CTRL_REG(ptdev, PWR_STATUS));
}

static void panthor_pwr_write_command(struct panthor_device *ptdev, u32 command,
			       u64 args)
{
	if (args)
		gpu_write64(ptdev, PWR_CTRL_REG(ptdev, PWR_CMDARG), args);
	gpu_write(ptdev, PWR_CTRL_REG(ptdev, PWR_COMMAND), command);
}

static bool reset_irq_raised(struct panthor_device *ptdev)
{
	KUNIT_STATIC_STUB_REDIRECT(reset_irq_raised, ptdev);
	return gpu_read(ptdev, PWR_CTRL_REG(ptdev, PWR_INT_RAWSTAT)) &
	       PWR_IRQ_RESET_COMPLETED;
}

static bool reset_completed(struct panthor_device *ptdev)
{
	KUNIT_STATIC_STUB_REDIRECT(reset_completed, ptdev);
	return (ptdev->pwr->pending_reqs & PWR_IRQ_RESET_COMPLETED) == 0;
}

static int panthor_pwr_reset(struct panthor_device *ptdev, u32 reset_cmd)
{
	unsigned long flags;

	if (!panthor_has_gpu_access(ptdev))
		return -ENODEV;

	spin_lock_irqsave(&ptdev->pwr->reqs_lock, flags);
	if (!drm_WARN_ON(&ptdev->base, !reset_completed(ptdev))) {
		ptdev->pwr->pending_reqs |= PWR_IRQ_RESET_COMPLETED;
		gpu_write(ptdev, PWR_CTRL_REG(ptdev, PWR_INT_CLEAR),
			  PWR_IRQ_RESET_COMPLETED);
		panthor_pwr_write_command(ptdev, reset_cmd, 0);
	}
	spin_unlock_irqrestore(&ptdev->pwr->reqs_lock, flags);

	if (!wait_event_timeout(ptdev->pwr->reqs_acked, reset_completed(ptdev),
				msecs_to_jiffies(PWR_RESET_TIMEOUT_MS))) {
		scoped_guard(spinlock_irqsave, &ptdev->pwr->reqs_lock) {
			if (!panthor_has_gpu_access(ptdev))
				return -ENODEV;
			if (!reset_completed(ptdev) && !reset_irq_raised(ptdev))
				return -ETIMEDOUT;
			ptdev->pwr->pending_reqs &= ~PWR_IRQ_RESET_COMPLETED;
		}
	}

	return 0;
}

static const char *get_domain_name(struct panthor_device *ptdev, u8 domain)
{
	switch (domain) {
	case PWR_COMMAND_DOMAIN_L2:
		return "L2";
	case PWR_COMMAND_DOMAIN_TILER:
		return "Tiler";
	case PWR_COMMAND_DOMAIN_SHADER:
		return "Shader";
	case PWR_COMMAND_DOMAIN_NEURAL:
		return "Neural";
	case PWR_COMMAND_DOMAIN_BASE:
		return "Base";
	case PWR_COMMAND_DOMAIN_STACK:
		return "Stack";
	}
	return "Unknown";
}

static u32 get_domain_base(u8 domain)
{
	switch (domain) {
	case PWR_COMMAND_DOMAIN_L2:
		return PWR_L2_PRESENT;
	case PWR_COMMAND_DOMAIN_TILER:
		return PWR_TILER_PRESENT;
	case PWR_COMMAND_DOMAIN_SHADER:
		return PWR_SHADER_PRESENT;
	case PWR_COMMAND_DOMAIN_NEURAL:
		return PWR_NEURAL_PRESENT;
	case PWR_COMMAND_DOMAIN_BASE:
		return PWR_BASE_PRESENT;
	case PWR_COMMAND_DOMAIN_STACK:
		return PWR_STACK_PRESENT;
	}
	return 0;
}

static u32 get_domain_present_reg(struct panthor_device *ptdev, u32 domain)
{
	return PWR_CTRL_REG(ptdev, get_domain_base(domain));
}

static u32 get_domain_ready_reg(struct panthor_device *ptdev, u32 domain)
{
	return PWR_CTRL_REG(ptdev, get_domain_base(domain)) +
	       (PWR_L2_READY - PWR_L2_PRESENT);
}

static u32 get_domain_pwrtrans_reg(struct panthor_device *ptdev, u32 domain)
{
	return PWR_CTRL_REG(ptdev, get_domain_base(domain)) +
	       (PWR_L2_PWRTRANS - PWR_L2_PRESENT);
}

static bool is_valid_domain(u32 domain)
{
	return get_domain_base(domain) != 0;
}

static bool has_nx(struct panthor_device *ptdev)
{
	return ptdev->gpu_info.gpu_features & GPU_FEATURES_NX;
}

static bool has_rtu(struct panthor_device *ptdev)
{
	return ptdev->gpu_info.gpu_features & GPU_FEATURES_RAY_TRAVERSAL;
}

static u8 get_domain_subdomain(struct panthor_device *ptdev, u32 domain)
{
	if ((domain == PWR_COMMAND_DOMAIN_SHADER) && has_rtu(ptdev))
		return PWR_COMMAND_SUBDOMAIN_RTU;

	return 0;
}

static bool always_on_enabled(struct panthor_device *ptdev)
{
	return ptdev->always_on;
}

static void inspect_info(struct panthor_device *ptdev, u32 domain, u64 endpoint)
{
	drm_dbg(&ptdev->base, "Domain:%s, endpoint:%llx, INSPECT: %llx",
		get_domain_name(ptdev, domain), endpoint,
		gpu_read64(ptdev, PWR_CTRL_REG(ptdev, PWR_CMDARG)));
}

static bool inspect_completed(struct panthor_device *ptdev)
{
	return !panthor_has_gpu_access(ptdev) ||
	       (!(ptdev->pwr->pending_reqs & PWR_IRQ_INSPECT_COMPLETED) &&
		!(panthor_pwr_read_status(ptdev) & PWR_STATUS_INSPECT_PENDING));
}

static void inspect_domain(struct panthor_device *ptdev, u32 domain, u64 endpoints)
{
	const u32 pwr_cmd = PWR_COMMAND_DEF(PWR_COMMAND_INSPECT, domain, 0);
	u8 bitp = 0;

	if (panthor_pwr_read_status(ptdev) & PWR_STATUS_INSPECT_PENDING) {
		drm_err(&ptdev->base, "INSPECT for %s domain pending",
			get_domain_name(ptdev, domain));
		return;
	}

	while (endpoints) {
		u64 endpoint = BIT_ULL(bitp);

		if (endpoints & endpoint) {
			unsigned long flags;

			spin_lock_irqsave(&ptdev->pwr->reqs_lock, flags);
			ptdev->pwr->pending_reqs |= PWR_IRQ_INSPECT_COMPLETED;
			panthor_pwr_write_command(ptdev, pwr_cmd, endpoint);
			spin_unlock_irqrestore(&ptdev->pwr->reqs_lock, flags);

			if (!wait_event_timeout(ptdev->pwr->reqs_acked, inspect_completed(ptdev),
						usecs_to_jiffies(PWR_INSPECT_TIMEOUT_US))) {
				spin_lock_irqsave(&ptdev->pwr->reqs_lock, flags);
				if (!inspect_completed(ptdev))
					drm_err(&ptdev->base, "INSPECT for %s domain endpoint (%llx) timedout",
						get_domain_name(ptdev, domain), endpoint);
				ptdev->pwr->pending_reqs &= ~PWR_IRQ_INSPECT_COMPLETED;
				spin_unlock_irqrestore(&ptdev->pwr->reqs_lock, flags);
			}

			inspect_info(ptdev, domain, endpoint);
			endpoints &= ~endpoint;
		}

		if (++bitp >= 64)
			break;
	}
}

static void panthor_pwr_inspect_domain(struct panthor_device *ptdev, u32 domain)
{
	const u32 pwr_status = panthor_pwr_read_status(ptdev);

	switch (domain) {
	case PWR_COMMAND_DOMAIN_L2:
		if (pwr_status & PWR_STATUS_DOMAIN_ALLOWED(PWR_COMMAND_DOMAIN_L2))
			inspect_domain(ptdev, PWR_COMMAND_DOMAIN_L2,
				       ptdev->gpu_info.l2_present);
		break;
	case PWR_COMMAND_DOMAIN_TILER:
		if (pwr_status & PWR_STATUS_DOMAIN_ALLOWED(PWR_COMMAND_DOMAIN_TILER))
			inspect_domain(ptdev, PWR_COMMAND_DOMAIN_TILER,
				       ptdev->gpu_info.tiler_present);
		break;
	case PWR_COMMAND_DOMAIN_SHADER:
		if (pwr_status & PWR_STATUS_DOMAIN_ALLOWED(PWR_COMMAND_DOMAIN_SHADER))
			inspect_domain(ptdev, PWR_COMMAND_DOMAIN_SHADER,
				       panthor_hw_get_shader_present(ptdev));
		break;
	case PWR_COMMAND_DOMAIN_NEURAL:
		if (has_nx(ptdev) &&
		    (pwr_status & PWR_STATUS_DOMAIN_ALLOWED(PWR_COMMAND_DOMAIN_NEURAL)))
			inspect_domain(ptdev, PWR_COMMAND_DOMAIN_NEURAL,
				       panthor_hw_get_neural_present(ptdev));
		break;
	default:
		drm_warn(&ptdev->base, "INSPECT for %s domain not allowed",
			 get_domain_name(ptdev, domain));
		break;
	}
}

static void panthor_pwr_gpu_info(struct panthor_device *ptdev, u32 domain)
{
	const u32 l2_present_reg = get_domain_present_reg(ptdev, PWR_COMMAND_DOMAIN_L2);
	const u32 l2_pwrtrans_reg = get_domain_pwrtrans_reg(ptdev, PWR_COMMAND_DOMAIN_L2);
	const u32 l2_ready_reg = get_domain_ready_reg(ptdev, PWR_COMMAND_DOMAIN_L2);
	const u32 tiler_present_reg = get_domain_present_reg(ptdev, PWR_COMMAND_DOMAIN_TILER);
	const u32 tiler_pwrtrans_reg = get_domain_pwrtrans_reg(ptdev, PWR_COMMAND_DOMAIN_TILER);
	const u32 tiler_ready_reg = get_domain_ready_reg(ptdev, PWR_COMMAND_DOMAIN_TILER);
	const u32 sh_present_reg = get_domain_present_reg(ptdev, PWR_COMMAND_DOMAIN_SHADER);
	const u32 sh_pwrtrans_reg = get_domain_pwrtrans_reg(ptdev, PWR_COMMAND_DOMAIN_SHADER);
	const u32 sh_ready_reg = get_domain_ready_reg(ptdev, PWR_COMMAND_DOMAIN_SHADER);
	const char *tiler_prefix = "TILER";

	drm_info(&ptdev->base, "GPU_FEATURES: 0x%016llx", ptdev->gpu_info.gpu_features);
	drm_info(&ptdev->base, "L2_PRESENT: 0x%016llx", gpu_read64(ptdev, l2_present_reg));
	drm_info(&ptdev->base, "L2_PWRTRANS: 0x%016llx", gpu_read64(ptdev, l2_pwrtrans_reg));
	drm_info(&ptdev->base, "L2_READY: 0x%016llx", gpu_read64(ptdev, l2_ready_reg));
	drm_info(&ptdev->base, "%s_PRESENT: 0x%016llx", tiler_prefix,
		 gpu_read64(ptdev, tiler_present_reg));
	drm_info(&ptdev->base, "%s_PWRTRANS: 0x%016llx", tiler_prefix,
		 gpu_read64(ptdev, tiler_pwrtrans_reg));
	drm_info(&ptdev->base, "%s_READY: 0x%016llx", tiler_prefix,
		 gpu_read64(ptdev, tiler_ready_reg));
	drm_info(&ptdev->base, "SHADER_PRESENT: 0x%016llx", gpu_read64(ptdev, sh_present_reg));
	drm_info(&ptdev->base, "SHADER_PWRTRANS: 0x%016llx", gpu_read64(ptdev, sh_pwrtrans_reg));
	drm_info(&ptdev->base, "SHADER_READY: 0x%016llx", gpu_read64(ptdev, sh_ready_reg));

	if (has_nx(ptdev)) {
		const u32 neural_present_reg =
				get_domain_present_reg(ptdev, PWR_COMMAND_DOMAIN_NEURAL);
		const u32 ne_pwrtrans_reg =
				get_domain_pwrtrans_reg(ptdev, PWR_COMMAND_DOMAIN_NEURAL);
		const u32 neural_ready_reg =
				get_domain_ready_reg(ptdev, PWR_COMMAND_DOMAIN_NEURAL);

		drm_info(&ptdev->base, "NEURAL_PRESENT: 0x%016llx",
			 gpu_read64(ptdev, neural_present_reg));
		drm_info(&ptdev->base, "NEURAL_PWRTRANS: 0x%016llx",
			 gpu_read64(ptdev, ne_pwrtrans_reg));
		drm_info(&ptdev->base, "NEURAL_READY: 0x%016llx",
			 gpu_read64(ptdev, neural_ready_reg));
	}

	panthor_pwr_inspect_domain(ptdev, domain);
}

static inline bool is_power_change_complete(struct panthor_device *ptdev, u32 ready_reg,
					    u32 pwrtrans_reg, u64 mask, bool is_power_on)
{
	bool ready_reg_status = is_power_on ?
				((mask & gpu_read64(ptdev, ready_reg)) == mask) :
				!(mask & gpu_read64(ptdev, ready_reg));

	return ready_reg_status && !(PWR_ALL_CORES_MASK & gpu_read64(ptdev, pwrtrans_reg));
}

#define wait_power_change_complete(dev, ready_reg, pwrtrans_reg, mask, is_power_on, val, \
				   timeout_us) \
	read_poll_timeout_atomic(is_power_change_complete, val, val, POWER_REG_POLL_DELAY_US, \
				 timeout_us, false, dev, ready_reg, pwrtrans_reg, mask, is_power_on)

#define wait_power_on_complete(dev, ready_reg, pwrtrans_reg, mask, val, timeout_us) \
	wait_power_change_complete(dev, ready_reg, pwrtrans_reg, mask, true, val, timeout_us)

#define wait_power_off_complete(dev, ready_reg, pwrtrans_reg, mask, val, timeout_us) \
	wait_power_change_complete(dev, ready_reg, pwrtrans_reg, mask, false, val, timeout_us)

static int panthor_pwr_domain_power_off(struct panthor_device *ptdev,
					u32 domain, u64 mask, u32 timeout_us)
{
	const char *domain_name = get_domain_name(ptdev, domain);
	u32 pwrtrans_reg = get_domain_pwrtrans_reg(ptdev, domain);
	u32 ready_reg = get_domain_ready_reg(ptdev, domain);
	u32 pwr_cmd = PWR_COMMAND_DEF(PWR_COMMAND_POWER_DOWN, domain,
				      get_domain_subdomain(ptdev, domain));
	bool val;
	int ret = 0;

	if (!is_valid_domain(domain))
		return -EINVAL;

	if (gpu_read64(ptdev, pwrtrans_reg)) {
		drm_err(&ptdev->base, "%s power is in transition", domain_name);
		panthor_pwr_gpu_info(ptdev, domain);
		return -EINVAL;
	}

	if (!panthor_has_gpu_access(ptdev))
		return -ENODEV;

	/* domain already powered off, return early */
	if (!(gpu_read64(ptdev, ready_reg) & mask))
		return 0;

	panthor_pwr_write_command(ptdev, pwr_cmd, mask);

	ret = wait_power_off_complete(ptdev, ready_reg, pwrtrans_reg, mask, val, timeout_us);
	if (ret) {
		drm_err(&ptdev->base,
			"timeout waiting on %s to power down, cmd(0x%x), arg(0x%llx)",
			domain_name, pwr_cmd, mask);
		panthor_pwr_gpu_info(ptdev, domain);
		return ret;
	}

	if (!panthor_has_gpu_access(ptdev))
		return -ENODEV;

	return 0;
}

static int panthor_pwr_domain_power_on(struct panthor_device *ptdev, u32 domain,
				       u64 mask, u32 timeout_us)
{
	const char *domain_name = get_domain_name(ptdev, domain);
	u32 pwrtrans_reg = get_domain_pwrtrans_reg(ptdev, domain);
	u32 ready_reg = get_domain_ready_reg(ptdev, domain);
	u32 pwr_cmd = PWR_COMMAND_DEF(PWR_COMMAND_POWER_UP, domain,
				      get_domain_subdomain(ptdev, domain));
	bool val;
	int ret = 0;

	if (!is_valid_domain(domain))
		return -EINVAL;

	if (gpu_read64(ptdev, pwrtrans_reg)) {
		drm_err(&ptdev->base, "%s power is in transition", domain_name);
		panthor_pwr_gpu_info(ptdev, domain);
		return -EINVAL;
	}

	if (!panthor_has_gpu_access(ptdev))
		return -ENODEV;

	/* domain already powered on, return early */
	if ((gpu_read64(ptdev, ready_reg) & mask) == mask)
		return 0;

	panthor_pwr_write_command(ptdev, pwr_cmd, mask);

	ret = wait_power_on_complete(ptdev, ready_reg, pwrtrans_reg, mask, val, timeout_us);
	if (ret) {
		if (!panthor_has_gpu_access(ptdev))
			return -ENODEV;

		drm_err(&ptdev->base,
			"timeout waiting on %s to power up, cmd(0x%x), arg(0x%llx)",
			domain_name, pwr_cmd, mask);
		panthor_pwr_gpu_info(ptdev, domain);
		return ret;
	}

	return 0;
}

/**
 * retract_domain() - Retract control of a domain from MCU
 * @ptdev: Device.
 * @domain: Domain to retract the control
 *
 * Retracting L2 domain is not expected since it won't be delegated.
 *
 * Return: 0 on success or retracted already.
 *         -EPERM if domain is L2.
 *         A negative error code otherwise.
 */
static int retract_domain(struct panthor_device *ptdev, u32 domain)
{
	const u32 pwr_cmd = PWR_COMMAND_DEF(PWR_COMMAND_RETRACT, domain, 0);
	const u32 pwr_status_reg = panthor_pwr_read_status(ptdev);
	const u32 delegated_mask = PWR_STATUS_DOMAIN_DELEGATED(domain);
	const u32 allow_mask = PWR_STATUS_DOMAIN_ALLOWED(domain);
	u64 val;
	int ret;

	if (WARN_ON(domain == PWR_COMMAND_DOMAIN_L2))
		return -EINVAL;

	if (WARN_ON(pwr_status_reg & PWR_STATUS_DOMAIN_DELEGATED(PWR_COMMAND_DOMAIN_L2)))
		return -EPERM;

	if (!(pwr_status_reg & delegated_mask)) {
		drm_dbg(&ptdev->base, "%s domain already retracted",
			get_domain_name(ptdev, domain));
		return 0;
	}

	ret = gpu_read64_poll_timeout(ptdev, PWR_CTRL_REG(ptdev, PWR_STATUS), val,
				      !(PWR_STATUS_RETRACT_PENDING & val), 0,
				      PWR_RETRACT_TIMEOUT_US);
	if (ret) {
		drm_err(&ptdev->base, "%s domain retract pending",
			get_domain_name(ptdev, domain));
		panthor_pwr_gpu_info(ptdev, domain);
		return ret;
	}

	if (!panthor_has_gpu_access(ptdev))
		return -ENODEV;

	panthor_pwr_write_command(ptdev, pwr_cmd, 0);

	/*
	 * On successful retraction
	 * allow-flag will be set with delegated-flag being cleared.
	 */
	ret = gpu_read64_poll_timeout(ptdev, PWR_CTRL_REG(ptdev, PWR_STATUS), val,
				      ((delegated_mask | allow_mask) & val) == allow_mask,
				      10, PWR_TRANSITION_TIMEOUT_US);
	if (ret) {
		drm_err(&ptdev->base, "Retracting %s domain timeout, cmd(0x%x)",
			get_domain_name(ptdev, domain), pwr_cmd);
		panthor_pwr_gpu_info(ptdev, domain);
		return ret;
	}

	if (!panthor_has_gpu_access(ptdev))
		return -ENODEV;

	return 0;
}

/**
 * delegate_domain() - Delegate control of a domain to MCU
 * @ptdev: Device.
 * @domain: Domain to delegate the control
 *
 * Delegating L2 domain is prohibited.
 *
 * Return: 0 on success or delegated already.
 *         -EPERM if domain is L2.
 *         A negative error code otherwise.
 */
static int delegate_domain(struct panthor_device *ptdev, u32 domain)
{
	const u32 pwr_cmd = PWR_COMMAND_DEF(PWR_COMMAND_DELEGATE, domain, 0);
	const u32 pwr_status_reg = panthor_pwr_read_status(ptdev);
	const u32 pwrtrans_reg = get_domain_pwrtrans_reg(ptdev, domain);
	const u32 allow_mask = PWR_STATUS_DOMAIN_ALLOWED(domain);
	const u32 delegated_mask = PWR_STATUS_DOMAIN_DELEGATED(domain);
	u64 val;
	int ret;

	if (WARN_ON(domain == PWR_COMMAND_DOMAIN_L2))
		return -EINVAL;

	if (pwr_status_reg & delegated_mask) {
		drm_dbg(&ptdev->base, "%s domain already delegated",
			get_domain_name(ptdev, domain));
		return 0;
	}

	/* Check if the command is allowed before delegating. */
	if (unlikely(!(pwr_status_reg & allow_mask))) {
		drm_warn(&ptdev->base, "Delegating %s domain not allowed",
			get_domain_name(ptdev, domain));
		return -EPERM;
	}

	if (unlikely(gpu_read64(ptdev, pwrtrans_reg))) {
		drm_warn(&ptdev->base, "%s domain power in transition",
			get_domain_name(ptdev, domain));
		return -EPERM;
	}

	panthor_pwr_write_command(ptdev, pwr_cmd, 0);

	/*
	 * On successful delegation
	 * allow-flag will be cleared with delegated-flag being set.
	 */
	ret = gpu_read64_poll_timeout(ptdev, PWR_CTRL_REG(ptdev, PWR_STATUS), val,
				      ((delegated_mask | allow_mask) & val) == delegated_mask,
				      10, PWR_TRANSITION_TIMEOUT_US);
	if (ret) {
		if (!panthor_has_gpu_access(ptdev))
			return -ENODEV;

		drm_err(&ptdev->base, "Delegating %s domain timeout, cmd(0x%x)",
			get_domain_name(ptdev, domain), pwr_cmd);
		panthor_pwr_gpu_info(ptdev, domain);
		return ret;
	}

	return 0;
}

void panthor_pwr_unplug(struct panthor_device *ptdev)
{
	unsigned long flags;

	if (!ptdev->pwr)
		return;

	/* Make sure the IRQ handler is not running after that point. */
	panthor_pwr_irq_suspend(&ptdev->pwr->irq);

	/* Wake-up all waiters. */
	spin_lock_irqsave(&ptdev->pwr->reqs_lock, flags);
	ptdev->pwr->pending_reqs = 0;
	wake_up_all(&ptdev->pwr->reqs_acked);
	spin_unlock_irqrestore(&ptdev->pwr->reqs_lock, flags);
}

int panthor_pwr_init(struct panthor_device *ptdev)
{
	struct panthor_pwr *pwr;
	int err, irq;

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_PWR_CONTROL))
		return 0;

	pwr = drmm_kzalloc(&ptdev->base, sizeof(*pwr), GFP_KERNEL);
	if (!pwr)
		return -ENOMEM;

	spin_lock_init(&pwr->core_mask_lock);
	spin_lock_init(&pwr->reqs_lock);
	init_waitqueue_head(&pwr->reqs_acked);
	ptdev->pwr = pwr;
	ptdev->pwr->shader_core_mask = panthor_hw_get_shader_present(ptdev);
	ptdev->pwr->neural_core_mask = panthor_hw_get_neural_present(ptdev);

	irq = platform_get_irq_byname(to_platform_device(ptdev->base.dev),
				      ptdev->hw->map.pwr_irq.name);
	if (irq < 0)
		return irq;

	err = panthor_request_pwr_irq(ptdev, &pwr->irq, irq, PWR_INTERRUPTS_MASK);
	if (err)
		return err;

	return 0;
}

int panthor_pwr_reset_fast(struct panthor_device *ptdev)
{
	int ret = 0;

	if (!ptdev->pwr)
		return 0;

	if (!(panthor_pwr_read_status(ptdev) & PWR_STATUS_ALLOW_FAST_RESET)) {
		drm_err(&ptdev->base, "RESET_FAST not allowed");
		return -EOPNOTSUPP;
	}

	ret = panthor_pwr_reset(ptdev, PWR_COMMAND_RESET_FAST);
	if (ret)
		drm_err(&ptdev->base, "RESET_FAST timeout");

	return ret;
}

int panthor_pwr_reset_soft(struct panthor_device *ptdev)
{
	int ret = 0;

	if (!ptdev->pwr)
		return 0;

	if (!(panthor_pwr_read_status(ptdev) & PWR_STATUS_ALLOW_SOFT_RESET)) {
		drm_err(&ptdev->base, "RESET_SOFT not allowed");
		return -EOPNOTSUPP;
	}

	trace_panthor_device_gpu_soft_reset_guard(ptdev);
	panthor_gpu_enable_protm_fault_irq(ptdev);

	ret = panthor_pwr_reset(ptdev, PWR_COMMAND_RESET_SOFT);
	if (ret) {
		trace_panthor_device_gpu_soft_reset_timedout(ptdev);
		drm_err(&ptdev->base, "RESET_SOFT timeout");
		return ret;
	}

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED))
		ptdev->pwr_control_delegated = false;

	return ret;
}

int panthor_pwr_retract_domains(struct panthor_device *ptdev)
{
	int ret;

	if (!ptdev->pwr)
		return 0;

	ret = retract_domain(ptdev, PWR_COMMAND_DOMAIN_TILER);
	if (ret)
		return ret;

	ret = retract_domain(ptdev, PWR_COMMAND_DOMAIN_SHADER);
	if (ret)
		return ret;

	if (has_nx(ptdev)) {
		ret = retract_domain(ptdev, PWR_COMMAND_DOMAIN_NEURAL);
		if (ret)
			return ret;
	}

	return 0;
}

int panthor_pwr_delegate_domains(struct panthor_device *ptdev)
{
	int ret;

	if (!ptdev->pwr)
		return 0;

	if (has_nx(ptdev)) {
		ret = delegate_domain(ptdev, PWR_COMMAND_DOMAIN_NEURAL);
		if (ret)
			return ret;
	}

	ret = delegate_domain(ptdev, PWR_COMMAND_DOMAIN_SHADER);
	if (ret)
		return ret;

	ret = delegate_domain(ptdev, PWR_COMMAND_DOMAIN_TILER);
	if (ret)
		return ret;

	return 0;
}

int panthor_pwr_all_domains_power_on(struct panthor_device *ptdev)
{
	int ret = 0;

	ret = panthor_pwr_domain_power_on(ptdev, PWR_COMMAND_DOMAIN_TILER,
					  ptdev->gpu_info.tiler_present,
					  PWR_TRANSITION_TIMEOUT_US);
	if (ret)
		return ret;

	ret = panthor_pwr_domain_power_on(ptdev, PWR_COMMAND_DOMAIN_SHADER,
					  ptdev->pwr->shader_core_mask,
					  PWR_TRANSITION_TIMEOUT_US);
	if (ret)
		return ret;

	if (has_nx(ptdev)) {
		ret = panthor_pwr_domain_power_on(ptdev, PWR_COMMAND_DOMAIN_NEURAL,
						  ptdev->pwr->neural_core_mask,
						  PWR_TRANSITION_TIMEOUT_US);
	}

	return ret;
}

int panthor_pwr_l2_power_off(struct panthor_device *ptdev)
{
	trace_panthor_device_l2_power_off_guard(ptdev);
	const u32 l2_allow_mask =
		PWR_STATUS_DOMAIN_ALLOWED(PWR_COMMAND_DOMAIN_L2);
	const u32 l2_pwrtrans_reg =
		get_domain_pwrtrans_reg(ptdev, PWR_COMMAND_DOMAIN_L2);
	const u32 tiler_pwrtrans_reg =
		get_domain_pwrtrans_reg(ptdev, PWR_COMMAND_DOMAIN_TILER);
	const u32 shader_pwrtrans_reg =
		get_domain_pwrtrans_reg(ptdev, PWR_COMMAND_DOMAIN_SHADER);
	const char *tiler_name = "tiler";
	u64 tiler_ready, shader_ready;
	u32 pwr_status;
	int ret;

	if (unlikely(!ptdev->pwr))
		return -ENODEV;

	if (!panthor_has_gpu_access(ptdev))
		return 0;

	pwr_status = panthor_pwr_read_status(ptdev);
	tiler_ready = gpu_read64(ptdev, get_domain_ready_reg(ptdev, PWR_COMMAND_DOMAIN_TILER));
	shader_ready = gpu_read64(ptdev, get_domain_ready_reg(ptdev, PWR_COMMAND_DOMAIN_SHADER));

	/* Abort if L2 power off constraints are not satisfied */
	if (!(pwr_status & l2_allow_mask)) {
		drm_warn(&ptdev->base, "Power off L2 domain not allowed");
		return 0;
	}

	if (gpu_read64(ptdev, l2_pwrtrans_reg)) {
		drm_warn(&ptdev->base, "L2 Power in transition");
		return 0;
	}

	/* Abort if sub domains are in power transition */
	if (gpu_read64(ptdev, shader_pwrtrans_reg)) {
		if (always_on_enabled(ptdev))
			drm_warn(&ptdev->base, "Can't power off L2 as shader power in transition");
		return 0;
	}

	if (gpu_read64(ptdev, tiler_pwrtrans_reg)) {
		if (always_on_enabled(ptdev))
			drm_warn(&ptdev->base, "Can't power off L2 as %s power in transition",
				 tiler_name);
		return 0;
	}

	if (has_nx(ptdev)) {
		const u64 ne_ready =
			gpu_read64(ptdev, get_domain_ready_reg(ptdev, PWR_COMMAND_DOMAIN_NEURAL));

		if (gpu_read64(ptdev, get_domain_pwrtrans_reg(ptdev, PWR_COMMAND_DOMAIN_NEURAL))) {
			if (always_on_enabled(ptdev))
				drm_warn(&ptdev->base,
					 "Can't power off L2 as neural power in transition");
			return 0;
		}

		if (ne_ready) {
			if (!always_on_enabled(ptdev)) {
				drm_dbg(&ptdev->base,
				"Can't power off L2 as neural on but host allowed to control");
				return 0;
			}

			ret = panthor_pwr_domain_power_off(ptdev, PWR_COMMAND_DOMAIN_NEURAL,
							   ptdev->pwr->neural_core_mask,
							   PWR_TRANSITION_TIMEOUT_US);
			if (ret)
				return ret;
		}

	}

	if (shader_ready) {
		if (!always_on_enabled(ptdev)) {
			drm_dbg(&ptdev->base,
				"Can't power off L2 as shader on but host not allowed to control");
			return 0;
		}
		ret = panthor_pwr_domain_power_off(ptdev, PWR_COMMAND_DOMAIN_SHADER,
						   ptdev->pwr->shader_core_mask,
						   PWR_TRANSITION_TIMEOUT_US);
		if (ret)
			return ret;
	}

	if (tiler_ready) {
		if (!always_on_enabled(ptdev)) {
			drm_dbg(&ptdev->base,
				"Can't power off L2 as %s on but host not allowed to control",
				tiler_name);
			return 0;
		}

		ret = panthor_pwr_domain_power_off(ptdev, PWR_COMMAND_DOMAIN_TILER,
						   ptdev->gpu_info.tiler_present,
						   PWR_TRANSITION_TIMEOUT_US);
		if (ret)
			return ret;
	}

	return panthor_pwr_domain_power_off(ptdev, PWR_COMMAND_DOMAIN_L2,
					    ptdev->gpu_info.l2_present,
					    PWR_TRANSITION_TIMEOUT_US);
}

int panthor_pwr_l2_power_on(struct panthor_device *ptdev)
{
	trace_panthor_device_l2_power_on_guard(ptdev);
	const u32 pwr_status = panthor_pwr_read_status(ptdev);
	const u32 l2_allow_mask =
		PWR_STATUS_DOMAIN_ALLOWED(PWR_COMMAND_DOMAIN_L2);
	int ret;

	if (!ptdev->pwr)
		return 0;

	if ((pwr_status & l2_allow_mask) == 0) {
		drm_warn(&ptdev->base, "Power on L2 domain not allowed");
		return -EPERM;
	}

	ret = panthor_pwr_domain_power_on(ptdev, PWR_COMMAND_DOMAIN_L2,
					  ptdev->gpu_info.l2_present,
					  PWR_TRANSITION_TIMEOUT_US);
	if (ret)
		return ret;

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED)) {
		if (ptdev->pwr_control_delegated) {
			/* The default state of the domains in POWER_CONTROL after a power cycle
			 * or GPU soft reset is retracted, therefore delegation must be done
			 * if the power control was previously delegated to FW.
			 */
			return panthor_pwr_delegate_domains(ptdev);
		}

		/* Domains must be powered before the FW boot if the power control
		 * was previously retracted, as CSGs can autoresume on warm boot.
		 */
		return panthor_pwr_all_domains_power_on(ptdev);
	}

	if (always_on_enabled(ptdev)) {
		panthor_pwr_retract_domains(ptdev);
		return panthor_pwr_all_domains_power_on(ptdev);
	}

	return panthor_pwr_delegate_domains(ptdev);
}

void panthor_pwr_suspend(struct panthor_device *ptdev)
{
	if (!ptdev->pwr)
		return;

	panthor_pwr_irq_suspend(&ptdev->pwr->irq);
}

void panthor_pwr_resume(struct panthor_device *ptdev)
{
	if (!ptdev->pwr)
		return;

	panthor_pwr_irq_resume(&ptdev->pwr->irq);
}

static inline u64 get_combined_core_mask(struct panthor_device *ptdev)
{
	lockdep_assert_held(&ptdev->pwr->core_mask_lock);

	return ptdev->pwr->shader_core_mask | ptdev->pwr->neural_core_mask;
}

static inline void set_core_mask(struct panthor_device *ptdev, u64 core_mask)
{
	lockdep_assert_held(&ptdev->pwr->core_mask_lock);

	ptdev->pwr->shader_core_mask = core_mask & panthor_hw_get_shader_present(ptdev);
	ptdev->pwr->neural_core_mask = core_mask & panthor_hw_get_neural_present(ptdev);

	trace_panthor_device_power_set_core_mask(ptdev, get_combined_core_mask(ptdev));
}

void panthor_pwr_restore_core_mask(struct panthor_device *ptdev)
{
	guard(spinlock)(&ptdev->pwr->core_mask_lock);

	/* Reset shader and neural core masks to respective *_present values. */
	set_core_mask(ptdev, U64_MAX);
}

#ifdef CONFIG_DEBUG_FS
static void suspend_gpu_work(struct panthor_device *ptdev)
{
	panthor_perf_suspend(ptdev);
	panthor_sched_suspend(ptdev);
	panthor_fw_suspend(ptdev);
}

static void resume_gpu_work(struct panthor_device *ptdev)
{
	panthor_fw_resume(ptdev);
	panthor_sched_resume(ptdev);
	panthor_perf_resume(ptdev);
}

static bool is_valid_core_mask(struct panthor_device *ptdev, u64 core_mask)
{
	const u64 shader_present = panthor_hw_get_shader_present(ptdev);
	const u64 neural_present = panthor_hw_get_neural_present(ptdev);
	bool invalid_shader_core_mask = shader_present && !(core_mask & shader_present);
	bool invalid_neural_core_mask = neural_present && !(core_mask & neural_present);
	bool core_mask_not_subset = core_mask & ~(shader_present | neural_present);
	bool success = !(invalid_shader_core_mask ||
			 invalid_neural_core_mask ||
			 core_mask_not_subset);

	if (invalid_shader_core_mask)
		drm_warn(&ptdev->base,
			 "Core_mask (0x%llx) must enable at least one present shader core (0x%llx)",
			 core_mask, shader_present);

	if (invalid_neural_core_mask)
		drm_warn(&ptdev->base,
			 "Core_mask (0x%llx) must enable at least one present neural core (0x%llx)",
			 core_mask, neural_present);

	if (core_mask_not_subset)
		drm_warn(&ptdev->base,
			 "Core_mask 0x%llx must be a subset of present shader (0x%llx) or neural (0x%llx) cores",
			 core_mask, shader_present, neural_present);

	return success;
}

static int power_down_cores(struct panthor_device *ptdev, u64 cores_to_power_down)
{
	int ret;
	u64 shader_cores = cores_to_power_down & panthor_hw_get_shader_present(ptdev);
	u64 neural_cores = cores_to_power_down & panthor_hw_get_neural_present(ptdev);

	if (neural_cores) {
		ret = panthor_pwr_domain_power_off(ptdev, PWR_COMMAND_DOMAIN_NEURAL,
						   neural_cores,
						   PWR_TRANSITION_TIMEOUT_US);
		if (ret) {
			drm_err(&ptdev->base, "Powering down neural cores (0x%llX) failed with err %d",
				neural_cores, ret);
			return ret;
		}
	}

	if (shader_cores) {
		ret = panthor_pwr_domain_power_off(ptdev, PWR_COMMAND_DOMAIN_SHADER,
						   shader_cores,
						   PWR_TRANSITION_TIMEOUT_US);
		if (ret) {
			drm_err(&ptdev->base, "Powering down shader cores (0x%llX) failed with err %d",
				shader_cores, ret);
			goto recover;
		}
	}

	return 0;

recover:
	if (neural_cores)
		WARN_ON(panthor_pwr_domain_power_on(ptdev, PWR_COMMAND_DOMAIN_NEURAL,
						    neural_cores,
						    PWR_TRANSITION_TIMEOUT_US));

	return ret;
}

static int power_up_cores(struct panthor_device *ptdev, u64 cores_to_power_up)
{
	int ret;
	u64 shader_cores = cores_to_power_up & panthor_hw_get_shader_present(ptdev);
	u64 neural_cores = cores_to_power_up & panthor_hw_get_neural_present(ptdev);

	if (shader_cores) {
		ret = panthor_pwr_domain_power_on(ptdev, PWR_COMMAND_DOMAIN_SHADER,
						  shader_cores,
						  PWR_TRANSITION_TIMEOUT_US);
		if (ret) {
			drm_err(&ptdev->base, "Powering up shader cores (0x%llX) failed with err %d",
				shader_cores, ret);
			return ret;
		}
	}

	if (neural_cores) {
		ret = panthor_pwr_domain_power_on(ptdev, PWR_COMMAND_DOMAIN_NEURAL,
						  neural_cores,
						  PWR_TRANSITION_TIMEOUT_US);
		if (ret) {
			drm_err(&ptdev->base, "Powering up neural cores (0x%llX) failed with err %d",
				neural_cores, ret);
			goto recover;
		}
	}

	return 0;

recover:
	if (shader_cores)
		WARN_ON(panthor_pwr_domain_power_off(ptdev, PWR_COMMAND_DOMAIN_SHADER,
						     shader_cores,
						     PWR_TRANSITION_TIMEOUT_US));

	return ret;
}

static int apply_core_mask(struct panthor_device *ptdev, u64 core_mask)
{
	int ret = 0;
	int cookie;
	u64 combined_cores;
	u64 cores_to_power_up, cores_to_power_down;
	bool active;

	if (!drm_dev_enter(&ptdev->base, &cookie))
		return -EBUSY;

	if (!is_valid_core_mask(ptdev, core_mask)) {
		ret = -EINVAL;
		goto exit;
	}

	/* Take pm.state lock to ensure panthor will not start resuming before we set core_mask */
	scoped_guard(mutex, &ptdev->pm.state_lock) {
		scoped_guard(spinlock, &ptdev->pwr->core_mask_lock) {

			if (!always_on_enabled(ptdev)) {
				drm_warn(&ptdev->base, "Core_mask is only available with always_on power policy");
				ret = -EINVAL;
				goto exit;
			}

			active = (pm_runtime_get_if_in_use(ptdev->base.dev) > 0);

			combined_cores = get_combined_core_mask(ptdev);

			if (core_mask == combined_cores)
				goto exit_runtime_put;

			set_core_mask(ptdev, core_mask);

			/* Core mask will be applied during resume */
			if (!active || panthor_device_reset_is_pending(ptdev))
				goto exit_runtime_put;
		}
	}

	cores_to_power_up = ~combined_cores & core_mask;
	cores_to_power_down = combined_cores & ~core_mask;

	if (cores_to_power_down) {
		suspend_gpu_work(ptdev);

		ret = power_down_cores(ptdev, cores_to_power_down);
		if (ret) {
			/* Restore previous core_mask in case of an error */
			scoped_guard(spinlock, &ptdev->pwr->core_mask_lock)
				set_core_mask(ptdev, combined_cores);

			goto exit_resume_gpu_work;
		}
	}

	ret = power_up_cores(ptdev, cores_to_power_up);
	if (ret) {
		if (cores_to_power_down) {
			int err;

			/* Restore cores previously powered down */
			err = power_up_cores(ptdev, cores_to_power_down);
			if (err)
				drm_err(&ptdev->base,
					"Restoring cores (0x%llX) failed with err %d",
					cores_to_power_down, err);
		}

		/* Restore previous core_mask in case of an error */
		scoped_guard(spinlock, &ptdev->pwr->core_mask_lock)
			set_core_mask(ptdev, combined_cores);
	}

exit_resume_gpu_work:
	if (cores_to_power_down)
		resume_gpu_work(ptdev);

exit_runtime_put:
	if (active)
		pm_runtime_put_autosuspend(ptdev->base.dev);

exit:
	drm_dev_exit(cookie);

	return ret;
}

static int core_mask_get(void *data, u64 *val)
{
	int ret = 0;
	struct panthor_device *ptdev = to_panthor_device(data);

	guard(spinlock)(&ptdev->pwr->core_mask_lock);

	if (!always_on_enabled(ptdev)) {
		drm_warn(&ptdev->base, "Core_mask is only available with always_on power policy");
		return -EINVAL;
	}

	*val = get_combined_core_mask(ptdev);

	return ret;
}

static int core_mask_set(void *data, u64 val)
{
	struct panthor_device *ptdev = to_panthor_device(data);

	return apply_core_mask(ptdev, val);
}

DEFINE_DEBUGFS_ATTRIBUTE(panthor_pwr_debugfs_core_mask_fops,
			 core_mask_get, core_mask_set,
			 "0x%llx\n");

void panthor_pwr_debugfs_init(struct drm_minor *minor)
{
	debugfs_create_file("core_mask", 0600, minor->debugfs_root,
			    minor->dev, &panthor_pwr_debugfs_core_mask_fops);
}
#endif

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST) && IS_ENABLED(CONFIG_DRM_PANTHOR_FW_SCHED)
#include "tests/panthor_pwr.c"
#endif
