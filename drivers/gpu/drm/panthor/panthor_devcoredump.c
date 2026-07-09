// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2026 ARM Limited. All rights reserved. */

#include <linux/ctype.h>
#include <linux/devcoredump.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_print.h>

#include <generated/utsrelease.h>

#include "panthor_devcoredump.h"
#include "panthor_mmu.h"

#define PANTHOR_COREDUMP_VERSION 1

static struct panthor_dev_snapshot *panthor_dev_snapshot(struct panthor_device *ptdev)
{
	struct panthor_dev_snapshot *snap;

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return snap;

	snap->ptdev = ptdev;
	snap->snapshot_time = ktime_get_real();
	snap->boot_time = ktime_get_boottime();

	spin_lock(&ptdev->reset.info_lock);
	BUILD_BUG_ON(sizeof(snap->reset_info) != sizeof(ptdev->reset.info));
	memcpy(&snap->reset_info, &ptdev->reset.info, sizeof(snap->reset_info));
	_panthor_reset_info_init(&ptdev->reset.info, NULL, 0, NULL);
	spin_unlock(&ptdev->reset.info_lock);

	panthor_mmu_snapshot(snap);

	return snap;
}

void panthor_dev_coredump_puts(struct drm_printer *printer, const void *data)
{
	const char *msg = data;

	drm_printf(printer, "Reason: %s\n", msg);
}

void panthor_dev_coredump_print_buffer(struct drm_printer *p, const void *data, size_t size)
{
	const char *cur = data;
	u64 dup_lines = 0;
	const int batch = 64; /* 64 is max supported by snprintf */
	size_t offset = 0;

	while (size >= batch) {
		if (cur != data && memcmp(cur, cur - batch, batch) == 0) {
			dup_lines++;
		} else {
			if (dup_lines)
				drm_printf(p, " *\n");
			drm_printf(p, " %08zx: %*phN\n", offset, batch, cur);
			dup_lines = 0;
		}

		cur += batch;
		size -= batch;
		offset += batch;
	}

	if (dup_lines) {
		if (dup_lines > 1)
			drm_printf(p, " *\n");
		/* Print last batch to make sure the size of the buffer will
		 * be interpreted correctly.
		 */
		drm_printf(p, " %08zx: %*phN\n", offset - batch, batch, cur - batch);
	}

	if (size)
		drm_printf(p, " %08zx: %*phN\n", offset, (int)size, cur);
}

static ssize_t panthor_dev_coredump_read(char *buffer, loff_t offset, size_t count,
			void *data, size_t datalen)
{
	struct panthor_dev_snapshot *snap = data;
	struct panthor_device *ptdev = snap->ptdev;
	struct drm_print_iterator iter;
	struct drm_printer p;
	struct timespec64 ts;
	struct drm_panthor_gpu_info *ginfo;

	iter.data = buffer;
	iter.offset = 0;
	iter.start = offset;
	iter.remain = count;

	p = drm_coredump_printer(&iter);

	drm_printf(&p, "Panthor Device Coredump\n");
	drm_printf(&p, "Coredump version: %d\n", PANTHOR_COREDUMP_VERSION);
	drm_printf(&p, "Kernel: %s\n", UTS_RELEASE);
	drm_printf(&p, "Driver version: %d.%d\n",
		ptdev->base.driver->major, ptdev->base.driver->minor);

	ginfo = &ptdev->gpu_info;
	drm_printf(&p, "Device: gpu_id: 0x%x, gpu_rev: 0x%x\n", ginfo->gpu_id, ginfo->gpu_rev);

	ts = ktime_to_timespec64(snap->snapshot_time);
	drm_printf(&p, "Snapshot time: %lld.%09ld\n", ts.tv_sec, ts.tv_nsec);

	ts = ktime_to_timespec64(snap->boot_time);
	drm_printf(&p, "Uptime: %lld.%09ld\n", ts.tv_sec, ts.tv_nsec);

	if (snap->reset_info.pid != -1) {
		const char *t = snap->reset_info.task_comm;

		drm_printf(&p, "PID: %d\n", snap->reset_info.pid);

		drm_printf(&p, "Process name: '");
		for (int i = 0; i < sizeof(snap->reset_info.task_comm) && t[i]; ++i) {
			if (isprint(t[i]))
				drm_printf(&p, "%c", t[i]);
			else
				drm_printf(&p, "<%d>", t[i]);
		}
		drm_printf(&p, "'\n");
	}

	panthor_mmu_snapshot_print(&p, &snap->mmu);

	drm_printf(&p, "Triggered from: %s (%s:%d)\n",
		snap->reset_info.func, snap->reset_info.file, snap->reset_info.line);

	/* Print reason as the last thing to make sure everything before is in
	 * well-defined order.
	 */
	if (snap->reset_info.print)
		snap->reset_info.print(&p, snap->reset_info.data);

	return count - iter.remain;
}

static void panthor_dev_coredump_free(void *data)
{
	struct panthor_dev_snapshot *snap = data;

	panthor_mmu_snapshot_free(&snap->mmu);

	if (snap->reset_info.data && snap->reset_info.free)
		snap->reset_info.free(snap->reset_info.data);

	kfree(data);
}

void panthor_dev_coredump(struct panthor_device *ptdev)
{
	struct drm_device *dev = &ptdev->base;
	struct panthor_dev_snapshot *snap;

	snap = panthor_dev_snapshot(ptdev);
	if (!snap)
		return;

	dev_coredumpm(dev->dev, THIS_MODULE, snap, 0, GFP_NOWAIT,
		      panthor_dev_coredump_read, panthor_dev_coredump_free);

	drm_info(dev, "Panthor device coredump file has been created\n");
	drm_info(dev, "Check /sys/class/drm/card%d/device/devcoredump/data\n",
		 dev->primary->index);
}
