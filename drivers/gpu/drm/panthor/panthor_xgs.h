/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_XGS_H__
#define __PANTHOR_XGS_H__

#include <linux/types.h>

struct drm_exec;
struct drm_panthor_xgs_op;
struct drm_panthor_xgs_queue_create;
struct drm_sched_job;
struct panthor_xgs_queue;
struct panthor_xgs_queue_pool;
struct panthor_file;
struct panthor_vm;

int panthor_xgs_queue_create(struct panthor_file *pfile, struct panthor_vm *vm,
			     int eventfd_sync_update, u32 *handle);
int panthor_xgs_queue_destroy(struct panthor_file *pfile, u32 handle);

void panthor_xgs_queue_put(struct panthor_xgs_queue *queue);

struct panthor_vm *panthor_xgs_queue_vm(struct panthor_xgs_queue *queue);

int panthor_xgs_queue_pool_create(struct panthor_file *pfile);
void panthor_xgs_queue_pool_destroy(struct panthor_file *pfile);

struct panthor_xgs_queue *
panthor_xgs_queue_pool_get_xgs_queue(struct panthor_xgs_queue_pool *pool,
				     unsigned long handle);

void panthor_xgs_queue_pool_recheck(struct panthor_file *ptfile);

struct drm_sched_job *
panthor_xgs_job_create(struct panthor_xgs_queue *queue,
		       struct drm_panthor_xgs_op *ops,
		       u32 ops_count,
		       u32 flags,
		       u64 drm_client_id);

void panthor_xgs_job_put(struct drm_sched_job *sched_job);
struct drm_sched_job *panthor_xgs_job_get(struct drm_sched_job *sched_job);

void panthor_xgs_job_update_resvs(struct drm_exec *exec, struct drm_sched_job *sched_job);

u32 panthor_xgs_queue_id(const struct panthor_xgs_queue *queue);
u32 panthor_xgs_job_id(const struct drm_sched_job *job);

int panthor_xgs_job_register_deps_fence_cb(struct drm_sched_job *sched_job,
					   struct dma_fence *fence);

void panthor_xgs_job_add_dependency_timer(struct drm_sched_job *sched_job);

void panthor_xgs_job_add_fence_signal_timer(struct drm_sched_job *sched_job);

#endif
