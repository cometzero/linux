// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <drm/drm_managed.h>

#include "panthor_device.h"
#include "panthor_gpu.h"
#include "panthor_gpu_metrics.h"
#include "panthor_hw.h"
#include "panthor_trace_power.h"
#include "panthor_regs.h"
#include "panthor_sched.h"

#define GET_BITS(x, hi, lo) (((x) & GENMASK((hi), (lo))) >> (lo))

/**
 * panthor_gpu_metrics_init() - initialize GPU metrics state
 * @ptdev: pointer to struct panthor_device.
 *
 * Return: 0 on success, -errno on failure.
 */
int panthor_gpu_metrics_init(struct panthor_device *ptdev)
{
	struct panthor_gpu_metrics *metrics;

	metrics = drmm_kzalloc(&ptdev->base, sizeof(*metrics), GFP_KERNEL);
	if (!metrics)
		return -ENOMEM;

	mutex_init(&metrics->mutex);

	mutex_init(&metrics->data.mutex);
	metrics->data.off = 0;

	mutex_init(&metrics->agg_data.mutex);
	metrics->agg_data.infos = (struct panthor_metric_info **)drmm_kzalloc(&ptdev->base,
		ptdev->fw->iface_ops->get_max_csgs(ptdev) * sizeof(struct panthor_metric_info *),
								GFP_KERNEL);
	if (IS_ERR_OR_NULL(metrics->agg_data.infos))
		return -ENOMEM;

	atomic_set(&metrics->agg_data.active_infos, 0);

	INIT_LIST_HEAD(&metrics->agg_data.infos_list);

	ptdev->gpu_metrics = metrics;

	return 0;
}

/**
 * panthor_gpu_metrics_unplug() - terminate GPU metrics state
 * @ptdev: pointer to struct panthor_device.
 */
void panthor_gpu_metrics_unplug(struct panthor_device *ptdev)
{
	panthor_gpu_metrics_disable(ptdev);
}

static void gpu_metrics_split_active_at(struct panthor_metric_info *info, u64 intermediate_end,
	u32 gpu_id)
{
	u64 partial_time = intermediate_end - info->last_start;

	info->last_end = intermediate_end;
	info->total_time += partial_time;
	trace_gpu_work_period(gpu_id, info->aid, info->start,
				info->last_end, info->total_time);

	info->start = info->last_end;
	info->last_start = info->start;
	info->total_time = 0;
}

static void metric_info_set_active(struct panthor_gpu_metrics_agg_data *agg_data,
	struct panthor_metric_info *info, s32 new_active)
{
	if (info->active < 0 && new_active >= 0)
		atomic_inc(&agg_data->active_infos);
	else if (info->active >= 0 && new_active < 0)
		atomic_dec(&agg_data->active_infos);

	info->active = new_active;
}

/**
 * gpu_metrics_check_one() - check metric info and possibly emit tracepoints
 * @ptdev: device
 * @agg_data: aggregated gpu metrics data
 * @info: metric info to check
 * @now: current time
 * @now_in_order: "now" is in order with the GPU metric events stream
 * @force: force tracepoint emission
 */
static void gpu_metrics_check_one(struct panthor_device *ptdev,
	struct panthor_gpu_metrics_agg_data *agg_data, struct panthor_metric_info *info,
	const u64 now, bool now_in_order, bool force)
{
	u32 gpu_id = ptdev->base.dev->id;

	if (now < info->start)
		return;

	WARN_ON(info->active < 0);

	if (info->active == 0) {
		if (info->total_time == 0) {
			metric_info_set_active(agg_data, info, -1);
			return;
		}

		while (info->last_end - info->start >= NSEC_PER_SEC) {
			u64 intermediate_end = info->start + NSEC_PER_SEC;
			u64 overflown_time = info->last_end - intermediate_end;

			trace_gpu_work_period(gpu_id, info->aid, info->start,
				intermediate_end, info->total_time - overflown_time);

			info->start = intermediate_end;
			info->last_start = info->start;
			info->total_time = overflown_time;
		}

		if (info->total_time == 0) {
			metric_info_set_active(agg_data, info, -1);
			return;
		}

		/* flush if range ended more than 100ms ago or it started more than 900ms ago */
		if (force || now >= info->last_end + NSEC_PER_SEC / 10 ||
				now >= info->start + 9 * NSEC_PER_SEC / 10) {
			trace_gpu_work_period(gpu_id, info->aid, info->start, info->last_end,
				info->total_time);
			info->total_time = 0;
			metric_info_set_active(agg_data, info, -1);
		}
	} else if (info->active > 0) {
		u64 limit, intermediate_end;

		if (now_in_order) {
			while (now - info->start >= NSEC_PER_SEC) {
				intermediate_end = info->start + NSEC_PER_SEC;
				gpu_metrics_split_active_at(info, intermediate_end, gpu_id);
			}
		}

		/* flush out if range started more than 1s ago
		 * (or 1.2s if time is not coming from GPU metric event)
		 */
		limit = NSEC_PER_SEC;

		if (!now_in_order)
			limit *= 1.2;

		if (force || now - info->start >= limit) {
			intermediate_end = MIN(info->start + NSEC_PER_SEC, now);

			gpu_metrics_split_active_at(info, intermediate_end, gpu_id);
		}
	}
}

static ssize_t gpu_metrics_consume_event(struct panthor_device *ptdev,
					struct panthor_gpu_metrics_agg_data *agg_data,
					const char *buf,
					size_t len)
{
	const struct gpu_metrics_event *event;
	struct panthor_metric_info *info;
	u8 csg_slot;
	bool act;
	u32 reserved;
	u16 size;
	u64 now;

	if (len < sizeof(struct gpu_metrics_event))
		return 0;

	event = (const void *) buf;

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_FW_SCHED)) {
		csg_slot = GET_BITS(event->csg_slot_act, 11, 0);
		reserved = GET_BITS(event->csg_slot_act, 14, 12);
		act = GET_BITS(event->csg_slot_act, 15, 15);
	} else {
		csg_slot = GET_BITS(event->csg_slot_act, 4, 0);
		act = GET_BITS(event->csg_slot_act, 5, 5);
		reserved = GET_BITS(event->csg_slot_act, 15, 6);
	}

	size = GET_BITS(event->csg_slot_act, 31, 16);

	if (reserved != 0 || size != 8)
		return -EOVERFLOW;

	if (csg_slot >= ptdev->fw->iface_ops->get_max_csgs(ptdev))
		return -EOVERFLOW;

	info = ptdev->gpu_metrics->agg_data.infos[csg_slot];

	pr_devel("csg_slot: %u, act: %u, tm: %llu, aid: %u\n", csg_slot, act,
		panthor_gpu_to_cpu_time(ptdev, event->timestamp), info ? info->aid : U32_MAX);

	if (info == NULL)
		return -ENODATA;

	now = panthor_gpu_to_cpu_time(ptdev, event->timestamp);

	if (info->active >= 0)
		gpu_metrics_check_one(ptdev, agg_data, info, now, true, false);

	/* is gpu activity starting? */
	if (act) {
		/* is gpu currently active? */
		if (info->active > 0) {
			metric_info_set_active(agg_data, info, info->active + 1);
		} else {
			/* gpu currently inactive */

			/* start new activity range */
			info->last_start = now;

			/* is it a new range? */
			if (info->active == -1) {
				/* reset other information */
				info->start = info->last_start;
				info->last_end = info->start;
				info->total_time = 0;
			}

			metric_info_set_active(agg_data, info, 1);
		}
	} else {
		/* is gpu currently active? */
		if (info->active > 0) {
			metric_info_set_active(agg_data, info, info->active - 1);

			/* is this final deactivation? */
			if (info->active == 0) {
				info->last_end = now;
				info->total_time += now - info->last_start;
			}
		}
	}

	if (info->active >= 0)
		gpu_metrics_check_one(ptdev, agg_data, info, now, true, false);

	return sizeof(struct gpu_metrics_event);
}

static void gpu_metrics_check_all(struct panthor_device *ptdev)
{
	struct panthor_gpu_metrics_agg_data *agg_data = &ptdev->gpu_metrics->agg_data;
	u64 gpu_now, now;
	struct panthor_metric_info *info, *tmp;

	guard(mutex)(&agg_data->mutex);

	if (agg_data->suspended)
		return;

	gpu_now = panthor_gpu_read_timestamp(ptdev);
	now = panthor_gpu_to_cpu_time(ptdev, gpu_now);

	list_for_each_entry_safe(info, tmp, &agg_data->infos_list, node)
		if (info->active >= 0)
			gpu_metrics_check_one(ptdev, agg_data, info, now, false, false);
}

static int gpu_metrics_consume_events(struct panthor_device *ptdev,
					struct panthor_gpu_metrics_agg_data *agg_data,
					const char *buf,
					size_t len)
{
	size_t all = 0;
	ssize_t consumed;

	do {
		consumed = gpu_metrics_consume_event(ptdev, agg_data, buf, len);
		if (consumed < 0)
			return consumed;

		buf += consumed;
		len -= consumed;
		all += consumed;
	} while (consumed > 0);

	return all;
}

static void gpu_metrics_consume_locked(struct panthor_device *ptdev,
				       struct panthor_gpu_metrics_data *data)
{
	struct panthor_gpu_metrics_agg_data *agg_data = &ptdev->gpu_metrics->agg_data;
	ssize_t consumed;

	lockdep_assert_held(&data->mutex);
	lockdep_assert_held(&agg_data->mutex);

	consumed = gpu_metrics_consume_events(ptdev, agg_data, data->data, data->off);

	if (consumed < 0) {
		if (consumed == -EOVERFLOW)
			drm_err(&ptdev->base, "GPU metrics: overflow, dropping whole buffer\n");
		else if (consumed == -ENODATA)
			drm_err(&ptdev->base, "GPU metrics: missing data, dropping whole buffer\n");
		panthor_gpu_metrics_reset(ptdev);
	} else if (consumed != data->off) {
		memmove(&data->data[0], &data->data[consumed], data->off - consumed);
		data->off -= consumed;
	} else {
		data->off = 0;
	}
}

static void gpu_metrics_consume(struct panthor_device *ptdev, struct panthor_gpu_metrics_data *data)
{
	struct panthor_gpu_metrics_agg_data *agg_data = &ptdev->gpu_metrics->agg_data;

	lockdep_assert_held(&data->mutex);

	guard(mutex)(&agg_data->mutex);

	gpu_metrics_consume_locked(ptdev, data);
}

static ssize_t gpu_metrics_read_and_consume(struct panthor_device *ptdev,
	struct panthor_gpu_metrics_data *data)
{
	ssize_t nread;

	guard(mutex)(&data->mutex);

	if (data->suspended)
		return 0;

	nread = panthor_gpu_metrics_read(ptdev);

	if (nread > 0)
		gpu_metrics_consume(ptdev, data);

	return nread;
}

/**
 * panthor_gpu_metrics_kthread() - GPU metrics main worker thread
 * @ptdev: pointer to panthor device
 *
 * Return: 0 on success, -errno on failure.
 */
int panthor_gpu_metrics_kthread(struct panthor_device *ptdev)
{
	struct panthor_gpu_metrics_data *data = &ptdev->gpu_metrics->data;
	bool stop = false;

	while (!stop) {
		ssize_t nread;

		do {
			nread = gpu_metrics_read_and_consume(ptdev, data);

			stop = kthread_should_stop();

			/* Give another thread a chance to call this function if we are
			 * not so far behind that the temporary buffer was not
			 * completely filled.
			 */
		} while (!stop && nread == sizeof(data->data));

		if (nread < 0)
			return nread;

		if (!stop) {
			struct panthor_gpu_metrics_agg_data *agg_data =
				&ptdev->gpu_metrics->agg_data;

			if (!list_empty(&agg_data->infos_list) &&
					atomic_read(&agg_data->active_infos) > 0) {
				if (agg_data->suspended) {
					mutex_lock(&ptdev->gpu_metrics->mutex);
					mutex_lock(&agg_data->mutex);

					WARN_ON_ONCE(agg_data->suspended &&
						!list_empty(&agg_data->infos_list) &&
						atomic_read(&agg_data->active_infos) > 0);

					mutex_unlock(&agg_data->mutex);
					mutex_unlock(&ptdev->gpu_metrics->mutex);
				}

				/* If we are suspending, active_infos should
				 * go down to zero from suspend. Skip full recheck
				 * for now. This check is racy.
				 */
				if (ptdev->base.dev->power.runtime_status == RPM_SUSPENDING)
					goto skip_recheck;

				ktime_t now = ktime_get();
				/* Look at the full state at most every 100ms.
				 * There's no point in doing this more often,
				 * and it reduces the chance of losing the race
				 * with suspend which will flush all active infos
				 * before panthor_device_resume_and_get returns.
				 */
				if (ktime_ms_delta(now, agg_data->last_full_check) < 100)
					goto skip_recheck;

				if (panthor_device_resume_and_get(ptdev))
					continue;

				gpu_metrics_check_all(ptdev);
				pm_runtime_put(ptdev->base.dev);
				agg_data->last_full_check = now;
			}

skip_recheck:
			usleep_range_idle(5000, 10000);
		}
	}

	return 0;
}

static struct panthor_metric_info *metric_info_get(struct panthor_device *ptdev, u32 aid)
{
	struct panthor_gpu_metrics_agg_data *agg_data;
	struct panthor_metric_info *info;

	if (!ptdev)
		return NULL;

	agg_data = &ptdev->gpu_metrics->agg_data;

	list_for_each_entry(info, &agg_data->infos_list, node) {
		if (info->aid == aid) {
			info->refcnt++;
			return info;
		}
	}

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (info) {
		info->aid = aid;
		info->active = -1;
		info->refcnt++;
		list_add(&info->node, &agg_data->infos_list);
	}

	return info;
}

static void metric_info_put(struct panthor_device *ptdev,
	struct panthor_gpu_metrics_agg_data *agg_data, struct panthor_metric_info *info)
{
	if (!info)
		return;

	if (--info->refcnt > 0)
		return;

	if (info->active >= 0) {
		WARN_ON(agg_data->suspended);
		const u64 gpu_now = panthor_gpu_read_timestamp(ptdev);
		const u64 now = panthor_gpu_to_cpu_time(ptdev, gpu_now);

		gpu_metrics_check_one(ptdev, agg_data, info, now, false, true);
	}

	metric_info_set_active(agg_data, info, -1);
	list_del(&info->node);
	kfree(info);
}

/**
 * panthor_gpu_metrics_csg_assigned() - notify GPU metrics subsys of CSG slot assignment
 * @ptdev: pointer to struct panthor_device.
 * @csg_id: CSG id
 * @aid: application identifier
 */
void panthor_gpu_metrics_csg_assigned(struct panthor_device *ptdev, u32 csg_id, u32 aid)
{
	struct panthor_gpu_metrics_agg_data *agg_data = &ptdev->gpu_metrics->agg_data;
	struct panthor_metric_info *metric_info;

	if (!ptdev->gpu_metrics->task)
		return;

	guard(mutex)(&agg_data->mutex);

	metric_info = metric_info_get(ptdev, aid);

	if (agg_data->infos[csg_id] == NULL)
		agg_data->infos[csg_id] = metric_info;
	else {
		WARN_ON(agg_data->infos[csg_id] != metric_info);
		metric_info_put(ptdev, agg_data, metric_info);
	}
}

/**
 * panthor_gpu_metrics_csg_unassigned() - notify GPU metrics subsys of CSG slot unassignement
 * @ptdev: pointer to struct panthor_device.
 * @csg_id: CSG id
 */
void panthor_gpu_metrics_csg_unassigned(struct panthor_device *ptdev, u32 csg_id)
{
	struct panthor_gpu_metrics_agg_data *agg_data;
	ssize_t nread;

	if (!ptdev->gpu_metrics->task)
		return;

	do {
		nread = gpu_metrics_read_and_consume(ptdev, &ptdev->gpu_metrics->data);
	} while (nread > 0);

	drm_WARN_ON(&ptdev->base, nread < 0);

	agg_data = &ptdev->gpu_metrics->agg_data;

	guard(mutex)(&agg_data->mutex);
	metric_info_put(ptdev, agg_data, agg_data->infos[csg_id]);
	agg_data->infos[csg_id] = NULL;
}

/**
 * panthor_gpu_metrics_enable() - Enable gathering of GPU metrics
 * @ptdev: Device.
 *
 * Starts GPU metrics thread
 *
 * Return: 0 on success, -errno on failure.
 */
int panthor_gpu_metrics_enable(struct panthor_device *ptdev)
{
	struct panthor_gpu_metrics *metrics = ptdev->gpu_metrics;
	struct task_struct *task;

	guard(mutex)(&metrics->mutex);

	drm_WARN_ON_ONCE(&ptdev->base, metrics->task);
	panthor_gpu_metrics_reset(ptdev);
	task = kthread_create(panthor_gpu_metrics_fn, ptdev, "panthor-gpu-metrics");
	if (IS_ERR(task))
		return -EINVAL;

	metrics->task = get_task_struct(task);
	panthor_sched_register_gpu_metrics(ptdev);
	wake_up_process(task);
	return 0;
}

/**
 * panthor_gpu_metrics_disable() - Disable gathering of GPU metrics
 * @ptdev: Device.
 *
 * Stops GPU metrics thread
 */
void panthor_gpu_metrics_disable(struct panthor_device *ptdev)
{
	struct panthor_gpu_metrics *metrics = ptdev->gpu_metrics;
	struct task_struct *task;

	task = metrics->task;
	if (!task)
		return;

	kthread_stop(task);

	guard(mutex)(&metrics->mutex);

	panthor_sched_deregister_gpu_metrics(ptdev);
	metrics->task = NULL;
	put_task_struct(task);
}

void panthor_gpu_metrics_suspend(struct panthor_device *ptdev)
{
	struct panthor_gpu_metrics *metrics = ptdev->gpu_metrics;
	struct panthor_gpu_metrics_data *data = &metrics->data;
	struct panthor_gpu_metrics_agg_data *agg_data = &metrics->agg_data;

	guard(mutex)(&metrics->mutex);

	if (metrics->task) {
		ssize_t nread;
		struct panthor_metric_info *info, *tmp;

		guard(mutex)(&data->mutex);
		guard(mutex)(&agg_data->mutex);

		do {
			nread = panthor_gpu_metrics_read(ptdev);

			if (nread > 0)
				gpu_metrics_consume_locked(ptdev, data);

		} while (nread > 0);

		drm_WARN_ON(&ptdev->base, nread < 0);

		list_for_each_entry_safe(info, tmp, &agg_data->infos_list, node) {
			if (info->active == 0) {
				gpu_metrics_check_one(ptdev, agg_data, info,
						      info->last_end, false, true);
			}
		}

		data->suspended = true;
		agg_data->suspended = true;
	} else {
		scoped_guard(mutex, &data->mutex) {
			WARN_ON(data->suspended);
			data->suspended = true;
		}

		scoped_guard(mutex, &agg_data->mutex) {
			WARN_ON(agg_data->suspended);
			agg_data->suspended = true;
		}
	}
}

void panthor_gpu_metrics_resume(struct panthor_device *ptdev)
{
	struct panthor_gpu_metrics_data *data = &ptdev->gpu_metrics->data;
	struct panthor_gpu_metrics_agg_data *agg_data = &ptdev->gpu_metrics->agg_data;

	scoped_guard(mutex, &data->mutex) {
		WARN_ON(!data->suspended);
		data->suspended = false;
	}

	scoped_guard(mutex, &agg_data->mutex) {
		WARN_ON(!agg_data->suspended);
		agg_data->suspended = false;
	}
}
