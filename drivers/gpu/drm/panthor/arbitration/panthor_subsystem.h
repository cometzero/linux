/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_SUBSYSTEM_H__
#define __PANTHOR_SUBSYSTEM_H__

#include <linux/types.h>
#include <linux/device.h>
#include <linux/pm_runtime.h>

#include "am/panthor_am_discover.h"

struct device;
struct resource;
struct panthor_subsystem;

enum panthor_subsystem_pm_state {
	PANTHOR_SUBSYS_PM_SUSPENDED = 0,
	PANTHOR_SUBSYS_PM_ACTIVE,
};

/**
 * enum panthor_subsystem_irq_state - IRQ state
 */
enum panthor_subsystem_irq_state {
	/** @PANTHOR_SUBSYS_IRQ_STATE_ACTIVE: IRQ is active and ready to process events. */
	PANTHOR_SUBSYS_IRQ_STATE_ACTIVE = 0,
	/** @PANTHOR_SUBSYS_IRQ_STATE_PROCESSING: IRQ is currently processing events. */
	PANTHOR_SUBSYS_IRQ_STATE_PROCESSING,
	/** @PANTHOR_SUBSYS_IRQ_STATE_SUSPENDED: IRQ is suspended. */
	PANTHOR_SUBSYS_IRQ_STATE_SUSPENDED,
	/** @PANTHOR_SUBSYS_IRQ_STATE_SUSPENDING: IRQ is being suspended. */
	PANTHOR_SUBSYS_IRQ_STATE_SUSPENDING,
};

struct panthor_subsystem_ops {
	int (*runtime_suspend)(struct device *dev);
	int (*runtime_resume)(struct device *dev);
	int (*runtime_idle)(struct device *dev);
	int (*suspend)(struct device *dev);
	int (*resume)(struct device *dev);
	void (*term)(struct panthor_subsystem *s);
};

struct panthor_subsystem {
	struct list_head node;
	struct device *dev;
	void __iomem *iomem;

	struct {
		int num;
		int flags;
		u32 mask;
		spinlock_t mask_lock;
		atomic_t state;
	} irq;

	struct panthor_am_discover props;
	const struct panthor_subsystem_ops *ops;

	atomic_t pm_state;

	void *priv;
};

struct panthor_subsystem *
panthor_subsystem_create(struct device *dev, struct resource *res);

void panthor_subsystem_destroy(struct panthor_subsystem *s);

static inline void panthor_subsystem_term(struct panthor_subsystem *s)
{
	if (s->ops && s->ops->term)
		s->ops->term(s);
}

static inline int panthor_subsystem_suspend(struct panthor_subsystem *s)
{
	int ret = 0;

	if (s->ops && s->ops->suspend)
		ret = s->ops->suspend(s->dev);

	atomic_set(&s->pm_state, PANTHOR_SUBSYS_PM_SUSPENDED);

	return ret;
}

static inline int panthor_subsystem_resume(struct panthor_subsystem *s)
{
	int ret = 0;

	if (s->ops && s->ops->resume)
		ret = s->ops->resume(s->dev);

	atomic_set(&s->pm_state, PANTHOR_SUBSYS_PM_ACTIVE);

	return ret;
}

static inline int panthor_subsystem_runtime_suspend(struct panthor_subsystem *s)
{
	int ret = 0;

	if (s->ops && s->ops->runtime_suspend)
		ret = s->ops->runtime_suspend(s->dev);

	atomic_set(&s->pm_state, PANTHOR_SUBSYS_PM_SUSPENDED);

	return ret;
}

static inline int panthor_subsystem_runtime_resume(struct panthor_subsystem *s)
{
	int ret = 0;

	if (s->ops && s->ops->runtime_resume)
		ret = s->ops->runtime_resume(s->dev);

	atomic_set(&s->pm_state, PANTHOR_SUBSYS_PM_ACTIVE);

	return ret;
}

static inline int panthor_subsystem_runtime_idle(struct panthor_subsystem *s)
{
	if (s->ops && s->ops->runtime_idle)
		return s->ops->runtime_idle(s->dev);

	return 0;
}

static inline bool panthor_subsystem_suspended(struct panthor_subsystem *s)
{
	return atomic_read(&s->pm_state) == PANTHOR_SUBSYS_PM_SUSPENDED;
}

static inline void panthor_subsystem_set_active(struct panthor_subsystem *s)
{
	atomic_set(&s->pm_state, PANTHOR_SUBSYS_PM_ACTIVE);
}

static inline void panthor_subsystem_runtime_mark_last_busy(struct panthor_subsystem *s)
{
	if (!s->dev->parent) {
		dev_warn(s->dev, "Subsystem does not have a parent");
		return;
	}

	pm_runtime_mark_last_busy(s->dev->parent);
}

static inline int panthor_subsystem_runtime_resume_and_get(struct panthor_subsystem *s)
{
	if (!s->dev->parent) {
		dev_warn(s->dev, "Subsystem does not have a parent");
		return -EINVAL;
	}

	return pm_runtime_resume_and_get(s->dev->parent);
}

static inline int panthor_subsystem_runtime_put(struct panthor_subsystem *s)
{
	if (!s->dev->parent) {
		dev_warn(s->dev, "Subsystem does not have a parent");
		return -EINVAL;
	}

	panthor_subsystem_runtime_mark_last_busy(s);
	return pm_runtime_put_autosuspend(s->dev->parent);
}

/**
 * panthor_subsystem_op_with_rollback - run subsystem operation with rollback
 * @__list:     struct list_head containing panthor subsystems.
 * @__s:        Variable to store the current subsystem. This will be the
 *              subsystem that triggeres the rollback on failure.
 * @__op:       Subsystem operation to execute.
 * @__rollback: Subsystem operation to rollback changes performed by @__op.
 *
 * Returns 0 on success, negative error code otherwise. @__s will contain the
 * subsytem that triggered the rollback on failure.
 */
#define panthor_subsystem_op_with_rollback(__list, __s, __op, __rollback)    \
	({                                                                   \
		struct panthor_subsystem *__tmp;                             \
		int __ret = 0;                                               \
		list_for_each_entry_safe(__s, __tmp, __list, node) {         \
			__ret = __op(__s);                                   \
			if (__ret)                                           \
				break;                                       \
		}                                                            \
		if (__ret && !list_is_first(&__s->node, __list)) {           \
			struct panthor_subsystem *__rs;                      \
			__rs = list_prev_entry(__s, node);                   \
			list_for_each_entry_from_reverse(__rs, __list, node) \
				__rollback(__rs);                            \
		}                                                            \
		__ret;                                                       \
	})

#endif /* __PANTHOR_SUBSYSTEM_H__ */
