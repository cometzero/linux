// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2018 Marty E. Plummer <hanetzer@startmail.com> */
/* Copyright 2019 Linaro, Ltd., Rob Herring <robh@kernel.org> */
/* Copyright 2019 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifdef CONFIG_ARM_ARCH_TIMER
#include <asm/arch_timer.h>
#endif

#include <linux/cleanup.h>
#include <linux/cred.h>
#include <linux/debugfs.h>
#include <linux/list.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/pagemap.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/sched/clock.h>
#include <linux/time64.h>
#include <linux/time_namespace.h>

#include <drm/drm_auth.h>
#include <drm/drm_debugfs.h>
#include <drm/drm_drv.h>
#include <drm/drm_exec.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_syncobj.h>
#include <drm/drm_utils.h>
#include <drm/gpu_scheduler.h>
#include <drm/panthor_drm.h>

#include "panthor_drv.h"
#include "panthor_xgs.h"
#include "panthor_device.h"
#include "panthor_fw.h"
#include "panthor_hw.h"
#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
#include "am/panthor_fw.h"
#include "am/panthor_fw_iface.h"
#else
#include "csf/panthor_fw.h"
#include "csf/panthor_fw_iface.h"
#endif
#include "panthor_gem.h"
#include "panthor_gpu.h"
#include "panthor_heap.h"
#include "panthor_mmu.h"
#include "panthor_perf.h"
#include "panthor_pwr.h"
#include "panthor_regs.h"
#include "panthor_sched.h"
#include "panthor_trace.h"
#include "include/panthor_utils.h"

/**
 * DOC: user <-> kernel object copy helpers.
 */

/**
 * panthor_set_uobj() - Copy kernel object to user object.
 * @usr_ptr: Users pointer.
 * @usr_size: Size of the user object.
 * @min_size: Minimum size for this object.
 * @kern_size: Size of the kernel object.
 * @in: Address of the kernel object to copy.
 *
 * Helper automating kernel -> user object copies.
 *
 * Don't use this function directly, use PANTHOR_UOBJ_SET() instead.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_set_uobj(u64 usr_ptr, u32 usr_size, u32 min_size, u32 kern_size, const void *in)
{
	/* User size shouldn't be smaller than the minimal object size. */
	if (usr_size < min_size)
		return -EINVAL;

	if (copy_to_user(u64_to_user_ptr(usr_ptr), in, min_t(u32, usr_size, kern_size)))
		return -EFAULT;

	/* When the kernel object is smaller than the user object, we fill the gap with
	 * zeros.
	 */
	if (usr_size > kern_size &&
	    clear_user(u64_to_user_ptr(usr_ptr + kern_size), usr_size - kern_size)) {
		return -EFAULT;
	}

	return 0;
}

/**
 * panthor_set_uobj_array() - Copy a kernel object array into a user object array.
 * @out: The object array to copy to.
 * @min_stride: Minimum array stride.
 * @obj_size: Kernel object size.
 * @in: Kernel object array to copy from.
 *
 * Helper automating kernel -> user object copies.
 *
 * Don't use this function directly, use PANTHOR_UOBJ_SET_ARRAY() instead.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_set_uobj_array(const struct drm_panthor_obj_array *out, u32 min_stride, u32 obj_size,
		       const void *in)
{
	if (out->stride < min_stride)
		return -EINVAL;

	if (!out->count)
		return 0;

	if (obj_size == out->stride) {
		if (copy_to_user(u64_to_user_ptr(out->array), in,
				 (unsigned long)obj_size * out->count))
			return -EFAULT;
	} else {
		u32 cpy_elem_size = min_t(u32, out->stride, obj_size);
		void __user *out_ptr = u64_to_user_ptr(out->array);
		const void *in_ptr = in;

		for (u32 i = 0; i < out->count; i++) {
			if (copy_to_user(out_ptr, in_ptr, cpy_elem_size))
				return -EFAULT;

			if (out->stride > obj_size &&
			    clear_user(out_ptr + cpy_elem_size, out->stride - obj_size)) {
				return -EFAULT;
			}

			out_ptr += out->stride;
			in_ptr += obj_size;
		}
	}

	return 0;
}

/**
 * panthor_get_uobj() - Copy user object to kernel object.
 * @usr_ptr: Users pointer.
 * @usr_size: Size of the user object.
 * @min_size: Minimum size for this object.
 * @kern_size: Kernel size of the object.
 *
 * Helper automating user -> kernel object copies.
 *
 * Don't use this function directly, use PANTHOR_UOBJ_GET() instead.
 *
 * Return: valid pointer on success, an encoded error code otherwise.
 */
static void*
panthor_get_uobj(u64 usr_ptr, u32 usr_size, u32 min_size, u32 kern_size)
{
	int ret;

	void *out_alloc __free(kvfree) = NULL;

	/* User size shouldn't be smaller than the minimal object size. */
	if (usr_size < min_size)
		return ERR_PTR(-EINVAL);

	out_alloc = kvmalloc(kern_size, GFP_KERNEL);
	if (!out_alloc)
		return ERR_PTR(-ENOMEM);

	ret = copy_struct_from_user(out_alloc, kern_size, u64_to_user_ptr(usr_ptr), usr_size);
	if (ret)
		return ERR_PTR(ret);

	return_ptr(out_alloc);
}

/**
 * panthor_get_uobj_array() - Copy a user object array into a kernel accessible object array.
 * @ptdev: Panthor device pointer.
 * @in: The object array to copy.
 * @min_stride: Minimum array stride.
 * @obj_size: Kernel object size.
 *
 * Helper automating user -> kernel object copies.
 *
 * Don't use this function directly, use PANTHOR_UOBJ_GET_ARRAY() instead.
 *
 * Return: newly allocated object array or an ERR_PTR on error. The array count is updated
 *         on return to the actual number of objects copied.
 */
static void *
panthor_get_uobj_array(struct panthor_device *ptdev, struct drm_panthor_obj_array *in,
		       u32 min_stride, u32 obj_size)
{
	int ret = 0;
	void *out_alloc;

	if (!in->count)
		return NULL;

	in->count = min(in->count, PAGE_SIZE / obj_size);

	/* User stride must be at least the minimum object size, otherwise it might
	 * lack useful information.
	 */
	if (in->stride < min_stride) {
		drm_dbg(&ptdev->base, "User object array stride value is too low");
		return ERR_PTR(-EINVAL);
	}

	out_alloc = kvmalloc_array(in->count, obj_size, GFP_KERNEL);
	if (!out_alloc)
		return ERR_PTR(-ENOMEM);

	if (obj_size == in->stride) {
		/* Fast path when user/kernel have the same uAPI header version. */
		if (copy_from_user(out_alloc, u64_to_user_ptr(in->array),
				   (unsigned long)obj_size * in->count))
			ret = -EFAULT;
	} else {
		void __user *in_ptr = u64_to_user_ptr(in->array);
		void *out_ptr = out_alloc;

		/* If the sizes differ, we need to copy elements one by one. */
		for (u32 i = 0; i < in->count; i++) {
			ret = copy_struct_from_user(out_ptr, obj_size, in_ptr, in->stride);
			if (ret) {
				in->count = i;
				break;
			}

			out_ptr += obj_size;
			in_ptr += in->stride;
		}
	}

	if (ret) {
		kvfree(out_alloc);
		return ERR_PTR(ret);
	}

	return out_alloc;
}

/**
 * PANTHOR_UOBJ_MIN_SIZE_INTERNAL() - Get the minimum user object size
 * @_typename: Object type.
 * @_last_mandatory_field: Last mandatory field.
 *
 * Get the minimum user object size based on the last mandatory field name,
 * A.K.A, the name of the last field of the structure at the time this
 * structure was added to the uAPI.
 *
 * Don't use directly, use PANTHOR_UOBJ_DECL() instead.
 */
#define PANTHOR_UOBJ_MIN_SIZE_INTERNAL(_typename, _last_mandatory_field) \
	(offsetof(_typename, _last_mandatory_field) + \
	 sizeof(((_typename *)NULL)->_last_mandatory_field))

/**
 * PANTHOR_UOBJ_DECL() - Declare a new uAPI object whose subject to
 * evolutions.
 * @_typename: Object type.
 * @_last_mandatory_field: Last mandatory field.
 *
 * Should be used to extend the PANTHOR_UOBJ_MIN_SIZE() list.
 */
#define PANTHOR_UOBJ_DECL(_typename, _last_mandatory_field) \
	_typename : PANTHOR_UOBJ_MIN_SIZE_INTERNAL(_typename, _last_mandatory_field)

/**
 * PANTHOR_UOBJ_MIN_SIZE() - Get the minimum size of a given uAPI object
 * @_obj_name: Object to get the minimum size of.
 *
 * Don't use this macro directly, it's automatically called by
 * PANTHOR_UOBJ_{SET,GET_ARRAY}().
 */
#define PANTHOR_UOBJ_MIN_SIZE(_obj_name) \
	_Generic(_obj_name, \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_gpu_info, tiler_present), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_csif_info, pad), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_timestamp_info, current_timestamp), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_group_priorities_info, pad), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_perf_info, shader_blocks), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_instr_info, pad), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_sync_op, timeline_value), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_queue_submit, syncs), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_queue_create, ringbuf_size), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_vm_bind_op, syncs), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_xgs_op, pad), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_perf_cmd_setup, shader_enable_mask), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_perf_cmd_start, user_data), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_perf_cmd_stop, user_data), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_perf_cmd_sample, user_data), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_queue_event, info), \
		 PANTHOR_UOBJ_DECL(struct drm_panthor_bo_sync_op, vm_id))

/**
 * PANTHOR_UOBJ_SET() - Copy a kernel object to a user object.
 * @_dest_usr_ptr: User pointer to copy to.
 * @_usr_size: Size of the user object.
 * @_src_obj: Kernel object to copy (not a pointer).
 *
 * Return: 0 on success, a negative error code otherwise.
 */
#define PANTHOR_UOBJ_SET(_dest_usr_ptr, _usr_size, _src_obj) \
	panthor_set_uobj(_dest_usr_ptr, _usr_size, \
			 PANTHOR_UOBJ_MIN_SIZE(_src_obj), \
			 sizeof(_src_obj), &(_src_obj))

/**
 * PANTHOR_UOBJ_SET_ARRAY() - Copies from _src_array to @_dest_drm_panthor_obj_array.array.
 * @_dest_drm_panthor_obj_array: The &struct drm_panthor_obj_array containing a __u64 raw
 * pointer to the destination C array in user space and the size of each array
 * element in user space (the 'stride').
 * @_src_array: The source C array object in kernel space.
 *
 * Return: Error code. See panthor_set_uobj_array().
 */
#define PANTHOR_UOBJ_SET_ARRAY(_dest_drm_panthor_obj_array, _src_array) \
	panthor_set_uobj_array(_dest_drm_panthor_obj_array, \
			       PANTHOR_UOBJ_MIN_SIZE((_src_array)[0]), \
			       sizeof((_src_array)[0]), _src_array)

/**
 * PANTHOR_UOBJ_GET() - Copies a user object from _usr_ptr to a kernel accessible _dest_ptr.
 * @_dest_ptr: Local variable
 * @_usr_size: Size of the user object.
 * @_usr_ptr: The pointer of the object in userspace.
 *
 * Return: Error code. See panthor_get_uobj().
 */
#define PANTHOR_UOBJ_GET(_dest_ptr, _usr_size, _usr_ptr) \
	({ \
		typeof(_dest_ptr) _tmp; \
		_tmp = panthor_get_uobj(_usr_ptr, _usr_size, \
				PANTHOR_UOBJ_MIN_SIZE(_tmp[0]), \
				sizeof(_tmp[0])); \
		if (!IS_ERR(_tmp)) \
			_dest_ptr = _tmp; \
		PTR_ERR_OR_ZERO(_tmp); \
	})

/**
 * PANTHOR_UOBJ_GET_ARRAY() - Copy a user object array to a kernel accessible
 * object array.
 * @_ptdev: Panthor device pointer.
 * @_dest_array: Local variable that will hold the newly allocated kernel
 * object array.
 * @_uobj_array: The drm_panthor_obj_array object describing the user object
 * array.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
#define PANTHOR_UOBJ_GET_ARRAY(_ptdev, _dest_array, _uobj_array) \
	({ \
		typeof(_dest_array) _tmp; \
		_tmp = panthor_get_uobj_array(_ptdev, _uobj_array, \
					      PANTHOR_UOBJ_MIN_SIZE((_dest_array)[0]), \
					      sizeof((_dest_array)[0])); \
		if (!IS_ERR(_tmp)) \
			_dest_array = _tmp; \
		PTR_ERR_OR_ZERO(_tmp); \
	})

/**
 * struct panthor_sync_signal - Represent a synchronization object point to attach
 * our job fence to.
 *
 * This structure is here to keep track of fences that are currently bound to
 * a specific syncobj point.
 *
 * At the beginning of a job submission, the fence
 * is retrieved from the syncobj itself, and can be NULL if no fence was attached
 * to this point.
 *
 * At the end, it points to the fence of the last job that had a
 * %DRM_PANTHOR_SYNC_OP_SIGNAL on this syncobj.
 *
 * With jobs being submitted in batches, the fence might change several times during
 * the process, allowing one job to wait on a job that's part of the same submission
 * but appears earlier in the drm_panthor_group_submit::queue_submits array.
 */
struct panthor_sync_signal {
	/** @node: list_head to track signal ops within a submit operation */
	struct list_head node;

	/** @handle: The syncobj handle. */
	u32 handle;

	/**
	 * @point: The syncobj point.
	 *
	 * Zero for regular syncobjs, and non-zero for timeline syncobjs.
	 */
	u64 point;

	/**
	 * @syncobj: The sync object pointed by @handle.
	 */
	struct drm_syncobj *syncobj;

	/**
	 * @chain: Chain object used to link the new fence to an existing
	 * timeline syncobj.
	 *
	 * NULL for regular syncobj, non-NULL for timeline syncobjs.
	 */
	struct dma_fence_chain *chain;

	/**
	 * @fence: The fence to assign to the syncobj or syncobj-point.
	 */
	struct dma_fence *fence;
};

/**
 * struct panthor_job_ctx - Job context
 */
struct panthor_job_ctx {
	/** @job: The job that is about to be submitted to drm_sched. */
	struct drm_sched_job *job;

	/** @syncops: Array of sync operations. */
	struct drm_panthor_sync_op *syncops;

	/** @syncop_count: Number of sync operations. */
	u32 syncop_count;
};

/**
 * struct panthor_submit_ctx - Submission context
 *
 * Anything that's related to a submission (%DRM_IOCTL_PANTHOR_VM_BIND or
 * %DRM_IOCTL_PANTHOR_GROUP_SUBMIT) is kept here, so we can automate the
 * initialization and cleanup steps.
 */
struct panthor_submit_ctx {
	/** @file: DRM file this submission happens on. */
	struct drm_file *file;

	/**
	 * @signals: List of struct panthor_sync_signal.
	 *
	 * %DRM_PANTHOR_SYNC_OP_SIGNAL operations will be recorded here,
	 * and %DRM_PANTHOR_SYNC_OP_WAIT will first check if an entry
	 * matching the syncobj+point exists before calling
	 * drm_syncobj_find_fence(). This allows us to describe dependencies
	 * existing between jobs that are part of the same batch.
	 */
	struct list_head signals;

	/** @jobs: Array of jobs. */
	struct panthor_job_ctx *jobs;

	/** @job_count: Number of entries in the @jobs array. */
	u32 job_count;

	/** @exec: drm_exec context used to acquire and prepare resv objects. */
	struct drm_exec exec;
};

#define PANTHOR_SYNC_OP_FLAGS_MASK \
	(DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK | DRM_PANTHOR_SYNC_OP_SIGNAL)

static bool sync_op_is_signal(const struct drm_panthor_sync_op *sync_op)
{
	return !!(sync_op->flags & DRM_PANTHOR_SYNC_OP_SIGNAL);
}

static bool sync_op_is_wait(const struct drm_panthor_sync_op *sync_op)
{
	/* Note that DRM_PANTHOR_SYNC_OP_WAIT == 0 */
	return !(sync_op->flags & DRM_PANTHOR_SYNC_OP_SIGNAL);
}

/**
 * panthor_check_sync_op() - Check drm_panthor_sync_op fields
 * @sync_op: The sync operation to check.
 *
 * Return: 0 on success, -EINVAL otherwise.
 */
static int
panthor_check_sync_op(const struct drm_panthor_sync_op *sync_op)
{
	u8 handle_type;

	if (sync_op->flags & ~PANTHOR_SYNC_OP_FLAGS_MASK)
		return -EINVAL;

	handle_type = sync_op->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
	if (handle_type != DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ &&
	    handle_type != DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ)
		return -EINVAL;

	if (handle_type == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ &&
	    sync_op->timeline_value != 0)
		return -EINVAL;

	return 0;
}

/**
 * panthor_sync_signal_free() - Release resources and free a panthor_sync_signal object
 * @sig_sync: Signal object to free.
 */
static void
panthor_sync_signal_free(struct panthor_sync_signal *sig_sync)
{
	if (!sig_sync)
		return;

	if (sig_sync->syncobj)
		drm_syncobj_put(sig_sync->syncobj);
	dma_fence_chain_free(sig_sync->chain);
	dma_fence_put(sig_sync->fence);
	kfree(sig_sync);
}

/**
 * panthor_submit_ctx_add_sync_signal() - Add a signal operation to a submit context
 * @ctx: Context to add the signal operation to.
 * @handle: Syncobj handle.
 * @point: Syncobj point.
 *
 * Return: 0 on success, otherwise negative error value.
 */
static int
panthor_submit_ctx_add_sync_signal(struct panthor_submit_ctx *ctx, u32 handle, u64 point)
{
	struct panthor_sync_signal *sig_sync;
	struct dma_fence *cur_fence;
	int ret;

	sig_sync = kzalloc(sizeof(*sig_sync), GFP_KERNEL);
	if (!sig_sync)
		return -ENOMEM;

	sig_sync->handle = handle;
	sig_sync->point = point;

	if (point > 0) {
		sig_sync->chain = dma_fence_chain_alloc();
		if (!sig_sync->chain) {
			ret = -ENOMEM;
			goto err_free_sig_sync;
		}
	}

	sig_sync->syncobj = drm_syncobj_find(ctx->file, handle);
	if (!sig_sync->syncobj) {
		ret = -EINVAL;
		goto err_free_sig_sync;
	}

	/* Retrieve the current fence attached to that point. It's
	 * perfectly fine to get a NULL fence here, it just means there's
	 * no fence attached to that point yet.
	 */
	if (!drm_syncobj_find_fence(ctx->file, handle, point, 0, &cur_fence))
		sig_sync->fence = cur_fence;

	list_add_tail(&sig_sync->node, &ctx->signals);

	return 0;

err_free_sig_sync:
	panthor_sync_signal_free(sig_sync);
	return ret;
}

/**
 * panthor_submit_ctx_search_sync_signal() - Search an existing signal operation in a
 * submit context.
 * @ctx: Context to search the signal operation in.
 * @handle: Syncobj handle.
 * @point: Syncobj point.
 *
 * Return: A valid panthor_sync_signal object if found, NULL otherwise.
 */
static struct panthor_sync_signal *
panthor_submit_ctx_search_sync_signal(struct panthor_submit_ctx *ctx, u32 handle, u64 point)
{
	struct panthor_sync_signal *sig_sync;

	list_for_each_entry(sig_sync, &ctx->signals, node) {
		if (handle == sig_sync->handle && point == sig_sync->point)
			return sig_sync;
	}

	return NULL;
}

/**
 * panthor_submit_ctx_add_job() - Add a job to a submit context
 * @ctx: Context to search the signal operation in.
 * @idx: Index of the job in the context.
 * @job: Job to add.
 * @syncs: Sync operations provided by userspace.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_submit_ctx_add_job(struct panthor_submit_ctx *ctx, u32 idx,
			   struct drm_sched_job *job,
			   struct drm_panthor_obj_array *syncs)
{
	int ret;
	int count = syncs->count;

	ctx->jobs[idx].job = job;

	struct drm_device *ddev = ctx->file->minor->dev;
	struct panthor_device *ptdev = to_panthor_device(ddev);

	ret = PANTHOR_UOBJ_GET_ARRAY(ptdev, ctx->jobs[idx].syncops, syncs);
	if (ret)
		return ret;
	if (count != syncs->count) {
		drm_dbg(&ptdev->base, "%s PANTHOR_UOBJ_GET_ARRAY unable to copy full array",
			 __func__);
		return -EINVAL;
	}

	ctx->jobs[idx].syncop_count = syncs->count;
	return 0;
}

/**
 * panthor_submit_ctx_get_sync_signal() - Search signal operation and add one if none was found.
 * @ctx: Context to search the signal operation in.
 * @handle: Syncobj handle.
 * @point: Syncobj point.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_submit_ctx_get_sync_signal(struct panthor_submit_ctx *ctx, u32 handle, u64 point)
{
	struct panthor_sync_signal *sig_sync;

	sig_sync = panthor_submit_ctx_search_sync_signal(ctx, handle, point);
	if (sig_sync)
		return 0;

	return panthor_submit_ctx_add_sync_signal(ctx, handle, point);
}

/**
 * panthor_submit_ctx_update_job_sync_signal_fences() - Update fences
 * on the signal operations specified by a job.
 * @ctx: Context to search the signal operation in.
 * @job_idx: Index of the job to operate on.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_submit_ctx_update_job_sync_signal_fences(struct panthor_submit_ctx *ctx,
						 u32 job_idx)
{
	struct panthor_device *ptdev = to_panthor_device(ctx->file->minor->dev);
	struct dma_fence *done_fence = &ctx->jobs[job_idx].job->s_fence->finished;
	const struct drm_panthor_sync_op *sync_ops = ctx->jobs[job_idx].syncops;
	u32 sync_op_count = ctx->jobs[job_idx].syncop_count;

	for (u32 i = 0; i < sync_op_count; i++) {
		struct dma_fence *old_fence;
		struct panthor_sync_signal *sig_sync;

		if (!sync_op_is_signal(&sync_ops[i]))
			continue;

		sig_sync = panthor_submit_ctx_search_sync_signal(ctx, sync_ops[i].handle,
								 sync_ops[i].timeline_value);
		if (drm_WARN_ON(&ptdev->base, !sig_sync))
			return -EINVAL;

		old_fence = sig_sync->fence;
		sig_sync->fence = dma_fence_get(done_fence);
		dma_fence_put(old_fence);

		if (drm_WARN_ON(&ptdev->base, !sig_sync->fence))
			return -EINVAL;
	}

	return 0;
}

/**
 * panthor_submit_ctx_collect_job_signal_ops() - Iterate over all job signal operations
 * and add them to the context.
 * @ctx: Context to search the signal operation in.
 * @job_idx: Index of the job to operate on.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_submit_ctx_collect_job_signal_ops(struct panthor_submit_ctx *ctx,
					  u32 job_idx)
{
	const struct drm_panthor_sync_op *sync_ops = ctx->jobs[job_idx].syncops;
	u32 sync_op_count = ctx->jobs[job_idx].syncop_count;

	for (u32 i = 0; i < sync_op_count; i++) {
		int ret;

		if (!sync_op_is_signal(&sync_ops[i]))
			continue;

		ret = panthor_check_sync_op(&sync_ops[i]);
		if (ret)
			return ret;

		ret = panthor_submit_ctx_get_sync_signal(ctx,
							 sync_ops[i].handle,
							 sync_ops[i].timeline_value);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * panthor_submit_ctx_push_fences() - Iterate over the signal array, and for each entry, push
 * the currently assigned fence to the associated syncobj.
 * @ctx: Context to push fences on.
 *
 * This is the last step of a submission procedure, and is done once we know the submission
 * is effective and job fences are guaranteed to be signaled in finite time.
 */
static void
panthor_submit_ctx_push_fences(struct panthor_submit_ctx *ctx)
{
	struct panthor_sync_signal *sig_sync;

	list_for_each_entry(sig_sync, &ctx->signals, node) {
		if (sig_sync->chain) {
			drm_syncobj_add_point(sig_sync->syncobj, sig_sync->chain,
					      sig_sync->fence, sig_sync->point);
			sig_sync->chain = NULL;
		} else {
			drm_syncobj_replace_fence(sig_sync->syncobj, sig_sync->fence);
		}
	}
}

/**
 * panthor_submit_ctx_add_sync_deps_to_job() - Add sync wait operations as
 * job dependencies.
 * @ctx: Submit context.
 * @job_idx: Index of the job to operate on.
 * @register_fence_cb: Callback to register dma_fence_cb functionality.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_submit_ctx_add_sync_deps_to_job(struct panthor_submit_ctx *ctx, u32 job_idx,
					int (*register_fence_cb)(struct drm_sched_job *sched_job,
								 struct dma_fence *fence))
{
	const struct drm_panthor_sync_op *sync_ops = ctx->jobs[job_idx].syncops;
	struct drm_sched_job *job = ctx->jobs[job_idx].job;
	u32 sync_op_count = ctx->jobs[job_idx].syncop_count;
	int ret = 0;

	for (u32 i = 0; i < sync_op_count; i++) {
		struct panthor_sync_signal *sig_sync;
		struct dma_fence *fence;

		if (!sync_op_is_wait(&sync_ops[i]))
			continue;

		ret = panthor_check_sync_op(&sync_ops[i]);
		if (ret)
			return ret;

		sig_sync = panthor_submit_ctx_search_sync_signal(ctx, sync_ops[i].handle,
								 sync_ops[i].timeline_value);
		if (sig_sync) {
			if (!sig_sync->fence)
				return -EINVAL;

			fence = dma_fence_get(sig_sync->fence);
		} else {
			ret = drm_syncobj_find_fence(ctx->file, sync_ops[i].handle,
						     sync_ops[i].timeline_value,
						     0, &fence);
			if (ret)
				return ret;
		}

		if (register_fence_cb) {
			ret = register_fence_cb(job, fence);
			if (ret)
				return ret;
		}

		ret = drm_sched_job_add_dependency(job, fence);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * panthor_submit_ctx_collect_jobs_signal_ops() - Collect all signal operations
 * and add them to the submit context.
 * @ctx: Submit context.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_submit_ctx_collect_jobs_signal_ops(struct panthor_submit_ctx *ctx)
{
	for (u32 i = 0; i < ctx->job_count; i++) {
		int ret;

		ret = panthor_submit_ctx_collect_job_signal_ops(ctx, i);
		if (ret)
			return ret;
	}

	return 0;
}

/**
 * panthor_submit_ctx_add_deps_and_arm_jobs() - Add jobs dependencies and arm jobs
 * @ctx: Submit context.
 * @register_fence_cb: Callback to register dma_fence_cb functionality.
 *
 * Must be called after the resv preparation has been taken care of.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int
panthor_submit_ctx_add_deps_and_arm_jobs(struct panthor_submit_ctx *ctx,
					 int (*register_fence_cb)(struct drm_sched_job *sched_job,
								  struct dma_fence *fence))
{
	for (u32 i = 0; i < ctx->job_count; i++) {
		int ret;

		ret = panthor_submit_ctx_add_sync_deps_to_job(ctx, i, register_fence_cb);
		if (ret)
			return ret;

		drm_sched_job_arm(ctx->jobs[i].job);

		ret = panthor_submit_ctx_update_job_sync_signal_fences(ctx, i);
		if (ret)
			return ret;
	}

	return 0;
}

/** panthor_submit_ctx_add_xgs_fence_timeout() - Add jobs FENCE_WAIT and FENCE_SIGNAL timeouts.
 * @ctx: Submit context.
 *
 * Must be called before pushing the jobs and giving ownership to the DRM scheduler.
 *
 */
static void panthor_submit_ctx_add_xgs_fence_timeout(struct panthor_submit_ctx *ctx)
{
	for (u32 i = 0; i < ctx->job_count; i++) {
		struct drm_sched_job *job = ctx->jobs[i].job;
		const u32 sync_op_count = ctx->jobs[i].syncop_count;
		const struct drm_panthor_sync_op *sync_ops = ctx->jobs[i].syncops;
		bool fence_signal_found = false;

		for (u32 i = 0; i < sync_op_count; i++)
			if (sync_op_is_signal(&sync_ops[i]))
				fence_signal_found = true;

		if (fence_signal_found)
			panthor_xgs_job_add_fence_signal_timer(job);

		if (IS_ENABLED(CONFIG_DRM_PANTHOR_FENCE_SIGNAL_TIMEOUT_DUMP) &&
		    !xa_empty(&job->dependencies))
			panthor_xgs_job_add_dependency_timer(job);
	}
}

/**
 * panthor_submit_ctx_push_jobs() - Push jobs to their scheduling entities.
 * @ctx: Submit context.
 * @upd_resvs: Callback used to update reservation objects that were previously
 * preapred.
 */
static void
panthor_submit_ctx_push_jobs(struct panthor_submit_ctx *ctx,
			     void (*upd_resvs)(struct drm_exec *, struct drm_sched_job *))
{
	for (u32 i = 0; i < ctx->job_count; i++) {
		upd_resvs(&ctx->exec, ctx->jobs[i].job);
		drm_sched_entity_push_job(ctx->jobs[i].job);

		/* Job is owned by the scheduler now. */
		ctx->jobs[i].job = NULL;
	}

	panthor_submit_ctx_push_fences(ctx);
}

/**
 * panthor_submit_ctx_init() - Initializes a submission context
 * @ctx: Submit context to initialize.
 * @file: drm_file this submission happens on.
 * @job_count: Number of jobs that will be submitted.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
static int panthor_submit_ctx_init(struct panthor_submit_ctx *ctx,
				   struct drm_file *file, u32 job_count)
{
	ctx->jobs = kvmalloc_array(job_count, sizeof(*ctx->jobs),
				   GFP_KERNEL | __GFP_ZERO);
	if (!ctx->jobs)
		return -ENOMEM;

	ctx->file = file;
	ctx->job_count = job_count;
	INIT_LIST_HEAD(&ctx->signals);
	drm_exec_init(&ctx->exec,
		      DRM_EXEC_INTERRUPTIBLE_WAIT | DRM_EXEC_IGNORE_DUPLICATES,
		      0);
	return 0;
}

/**
 * panthor_submit_ctx_cleanup() - Cleanup a submission context
 * @ctx: Submit context to cleanup.
 * @job_put: Job put callback.
 */
static void panthor_submit_ctx_cleanup(struct panthor_submit_ctx *ctx,
				       void (*job_put)(struct drm_sched_job *))
{
	struct panthor_sync_signal *sig_sync, *tmp;
	unsigned long i;

	drm_exec_fini(&ctx->exec);

	list_for_each_entry_safe(sig_sync, tmp, &ctx->signals, node)
		panthor_sync_signal_free(sig_sync);

	for (i = 0; i < ctx->job_count; i++) {
		job_put(ctx->jobs[i].job);
		kvfree(ctx->jobs[i].syncops);
	}

	kvfree(ctx->jobs);
}

#define VALID_TIMESTAMP_QUERY_FLAGS \
		(DRM_PANTHOR_TIMESTAMP_GPU | \
		 DRM_PANTHOR_TIMESTAMP_CPU_TYPE_MASK | \
		 DRM_PANTHOR_TIMESTAMP_GPU_OFFSET | \
		 DRM_PANTHOR_TIMESTAMP_GPU_CYCLE_COUNT | \
		 DRM_PANTHOR_TIMESTAMP_FREQ | \
		 DRM_PANTHOR_TIMESTAMP_DURATION)

static int panthor_query_timestamp_info(struct panthor_device *ptdev,
					struct drm_panthor_timestamp_info *arg)
{
	int ret;
	u32 flags;
	unsigned long irq_flags;
	struct timespec64 cpu_ts;
	u64 query_start_time;
	bool minimize_interruption;
	u32 timestamp_types = 0;

	if (arg->flags != 0) {
		flags = arg->flags;
	} else {
		/*
		 * If flags are 0, then ask for the same things that we asked
		 * for before flags were added.
		 */
		flags = DRM_PANTHOR_TIMESTAMP_GPU |
			DRM_PANTHOR_TIMESTAMP_GPU_OFFSET |
			DRM_PANTHOR_TIMESTAMP_FREQ;
	}

	switch (flags & DRM_PANTHOR_TIMESTAMP_CPU_TYPE_MASK) {
	case DRM_PANTHOR_TIMESTAMP_CPU_NONE:
		break;
	case DRM_PANTHOR_TIMESTAMP_CPU_MONOTONIC:
	case DRM_PANTHOR_TIMESTAMP_CPU_MONOTONIC_RAW:
		timestamp_types++;
		break;
	default:
		return -EINVAL;
	}

	if (flags & ~VALID_TIMESTAMP_QUERY_FLAGS)
		return -EINVAL;

	if (flags & DRM_PANTHOR_TIMESTAMP_GPU)
		timestamp_types++;
	if (flags & DRM_PANTHOR_TIMESTAMP_GPU_CYCLE_COUNT)
		timestamp_types++;

	/* If user asked to obtain timestamps from more than one source,
	 * then it very likely means they want them to be as close as possible.
	 * If they asked for duration, then that likely means that they
	 * want to know how long obtaining timestamp takes, without random
	 * events, like process scheduling or interrupts.
	 */
	minimize_interruption =
		(flags & DRM_PANTHOR_TIMESTAMP_DURATION) ||
		(timestamp_types >= 2);

	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		return ret;

	if (flags & DRM_PANTHOR_TIMESTAMP_FREQ) {
#ifdef CONFIG_ARM_ARCH_TIMER
		arg->timestamp_frequency = arch_timer_get_cntfrq();
#else
		arg->timestamp_frequency = 0;
#endif
	} else {
		arg->timestamp_frequency = 0;
	}

	if (flags & DRM_PANTHOR_TIMESTAMP_GPU_OFFSET)
		arg->timestamp_offset = panthor_gpu_read_timestamp_offset(ptdev);
	else
		arg->timestamp_offset = 0;

	if (minimize_interruption) {
		preempt_disable();
		local_irq_save(irq_flags);
	}

	if (flags & DRM_PANTHOR_TIMESTAMP_DURATION)
		query_start_time = local_clock();
	else
		query_start_time = 0;

	if (flags & DRM_PANTHOR_TIMESTAMP_GPU)
		arg->current_timestamp = panthor_gpu_read_timestamp(ptdev);
	else
		arg->current_timestamp = 0;

	switch (flags & DRM_PANTHOR_TIMESTAMP_CPU_TYPE_MASK) {
	case DRM_PANTHOR_TIMESTAMP_CPU_MONOTONIC:
		ktime_get_ts64(&cpu_ts);
		break;
	case DRM_PANTHOR_TIMESTAMP_CPU_MONOTONIC_RAW:
		ktime_get_raw_ts64(&cpu_ts);
		break;
	default:
		break;
	}

	if (flags & DRM_PANTHOR_TIMESTAMP_GPU_CYCLE_COUNT)
		arg->cycle_count = panthor_gpu_read_cycle_count(ptdev);
	else
		arg->cycle_count = 0;

	if (flags & DRM_PANTHOR_TIMESTAMP_DURATION)
		arg->duration_nsec = local_clock() - query_start_time;
	else
		arg->duration_nsec = 0;

	if (minimize_interruption) {
		local_irq_restore(irq_flags);
		preempt_enable();
	}

	if (flags & DRM_PANTHOR_TIMESTAMP_CPU_TYPE_MASK) {
		timens_add_monotonic(&cpu_ts);

		arg->cpu_timestamp_sec = cpu_ts.tv_sec;
		arg->cpu_timestamp_nsec = cpu_ts.tv_nsec;
	} else {
		arg->cpu_timestamp_sec = 0;
		arg->cpu_timestamp_nsec = 0;
	}

	pm_runtime_put(ptdev->base.dev);
	return 0;
}

static int group_priority_permit(struct drm_file *file,
				 u8 priority)
{
	/* Ensure that priority is valid */
	if (priority > PANTHOR_GROUP_PRIORITY_REALTIME)
		return -EINVAL;

	/* Medium priority and below are always allowed */
	if (priority <= PANTHOR_GROUP_PRIORITY_MEDIUM)
		return 0;

	/* Higher priorities require CAP_SYS_NICE or DRM_MASTER */
	if (capable(CAP_SYS_NICE) || drm_is_current_master(file))
		return 0;

	return -EACCES;
}

static void panthor_query_group_priorities_info(struct drm_file *file,
						struct drm_panthor_group_priorities_info *arg)
{
	int prio;

	memset(arg, 0, sizeof(*arg));
	for (prio = PANTHOR_GROUP_PRIORITY_REALTIME; prio >= 0; prio--) {
		if (!group_priority_permit(file, prio))
			arg->allowed_mask |= BIT(prio);
	}
}

static int panthor_ioctl_dev_query(struct drm_device *ddev, void *data, struct drm_file *file)
{
	struct panthor_device *ptdev = to_panthor_device(ddev);
	struct drm_panthor_dev_query *args = data;
	struct drm_panthor_timestamp_info timestamp_info;
	struct drm_panthor_group_priorities_info priorities_info;
	int ret;

	trace_panthor_device_generic_work_guard(ptdev, "ioctl", "panthor_ioctl_dev_query");

	if (!args->pointer) {
		switch (args->type) {
		case DRM_PANTHOR_DEV_QUERY_GPU_INFO:
			args->size = sizeof(ptdev->gpu_info);
			return 0;

		case DRM_PANTHOR_DEV_QUERY_CSIF_INFO:
			args->size = sizeof(ptdev->csif_info);
			return 0;

		case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO:
			args->size = sizeof(timestamp_info);
			return 0;

		case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO:
			args->size = sizeof(priorities_info);
			return 0;

		case DRM_PANTHOR_DEV_QUERY_PERF_INFO:
			args->size = sizeof(ptdev->perf_info);
			return 0;

		case DRM_PANTHOR_DEV_QUERY_INSTR_INFO:
			args->size = sizeof(ptdev->instr_info);
			return 0;

		default:
			return -EINVAL;
		}
	}

	switch (args->type) {
	case DRM_PANTHOR_DEV_QUERY_GPU_INFO:
		return PANTHOR_UOBJ_SET(args->pointer, args->size, ptdev->gpu_info);

	case DRM_PANTHOR_DEV_QUERY_CSIF_INFO:
		return PANTHOR_UOBJ_SET(args->pointer, args->size, ptdev->csif_info);

	case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO:
		ret = copy_struct_from_user(&timestamp_info,
					    sizeof(timestamp_info),
					    u64_to_user_ptr(args->pointer),
					    args->size);
		if (ret)
			return ret;

		ret = panthor_query_timestamp_info(ptdev, &timestamp_info);
		if (ret)
			return ret;

		return PANTHOR_UOBJ_SET(args->pointer, args->size, timestamp_info);

	case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO:
		panthor_query_group_priorities_info(file, &priorities_info);
		return PANTHOR_UOBJ_SET(args->pointer, args->size, priorities_info);

	case DRM_PANTHOR_DEV_QUERY_PERF_INFO:
		return PANTHOR_UOBJ_SET(args->pointer, args->size, ptdev->perf_info);

	case DRM_PANTHOR_DEV_QUERY_INSTR_INFO:
		return PANTHOR_UOBJ_SET(args->pointer, args->size, ptdev->instr_info);

	default:
		return -EINVAL;
	}
}

#define PANTHOR_VM_CREATE_FLAGS			0

static int panthor_ioctl_vm_create(struct drm_device *ddev, void *data,
				   struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_vm_create *args = data;
	int cookie, ret;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl", "panthor_ioctl_vm_create");

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	ret = panthor_vm_pool_create_vm(pfile, args);
	if (ret >= 0) {
		args->id = ret;
		ret = 0;
	}

	drm_dev_exit(cookie);
	return ret;
}

static int panthor_ioctl_vm_destroy(struct drm_device *ddev, void *data,
				    struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_vm_destroy *args = data;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl", "panthor_ioctl_vm_destroy");

	if (args->pad)
		return -EINVAL;

	struct panthor_vm *vm __free(panthor_vm_put) = panthor_vm_pool_get_vm(pfile->vms, args->id);

	if (!vm)
		return -EINVAL;

	return panthor_vm_pool_destroy_vm(pfile->vms, args->id);
}

#define PANTHOR_BO_FLAGS (DRM_PANTHOR_BO_NO_MMAP | \
			  DRM_PANTHOR_BO_WB_MMAP | \
			  DRM_PANTHOR_BO_DUMP_ON_CRASH | \
			  DRM_PANTHOR_BO_FOR_SYNC_MEM | \
			  DRM_PANTHOR_BO_ALLOC_ON_FAULT)

static int panthor_ioctl_bo_create(struct drm_device *ddev, void *data,
				   struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_bo_create *args = data;
	struct panthor_vm *vm = NULL;
	int cookie, ret;

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	if (!args->size || (args->flags & ~PANTHOR_BO_FLAGS)) {
		drm_dev_exit(cookie);
		return -EINVAL;
	}

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
		"panthor_ioctl_bo_create");

	if ((args->flags & DRM_PANTHOR_BO_FOR_SYNC_MEM) && !args->exclusive_vm_id) {
		drm_dev_exit(cookie);
		return -EINVAL;
	}

	if ((args->flags & DRM_PANTHOR_BO_NO_MMAP) &&
	    (args->flags & DRM_PANTHOR_BO_WB_MMAP)) {
		drm_dev_exit(cookie);
		return -EINVAL;
	}

	if (args->exclusive_vm_id) {
		vm = panthor_vm_pool_get_vm(pfile->vms, args->exclusive_vm_id);
		if (!vm) {
			drm_dev_exit(cookie);
			return -EINVAL;
		}
	}

	trace_panthor_vm_generic_work_guard(pfile->ptdev, vm, "ioctl",
		"panthor_ioctl_bo_create");

	ret = panthor_gem_create_with_handle(file, ddev, vm, &args->size,
					     args->flags, &args->handle,
					     &args->sync_offset,
					     args->alloc_on_fault_granularity);

	panthor_vm_put(vm);

	drm_dev_exit(cookie);
	return ret;
}

static int panthor_ioctl_bo_mmap_offset(struct drm_device *ddev, void *data,
					struct drm_file *file)
{
	struct drm_panthor_bo_mmap_offset *args = data;
	struct panthor_gem_object *bo;
	struct drm_gem_object *obj;
	int ret;

	if (args->pad)
		return -EINVAL;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;

	bo = to_panthor_bo(obj);

	/* Don't allow CPU mapping of AOF objects as pages are not pinned. */
	if (bo->flags & DRM_PANTHOR_BO_ALLOC_ON_FAULT) {
		ret = -EINVAL;
		goto out;
	}

	if (bo->flags & DRM_PANTHOR_BO_NO_MMAP) {
		ret = -EPERM;
		goto out;
	}

	ret = drm_gem_create_mmap_offset(obj);
	if (ret)
		goto out;

	args->offset = drm_vma_node_offset_addr(&obj->vma_node);

out:
	drm_gem_object_put(obj);
	return ret;
}

static int panthor_ioctl_group_submit(struct drm_device *ddev, void *data,
				      struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_group_submit *args = data;
	struct drm_panthor_queue_submit *jobs_args;
	struct panthor_submit_ctx ctx;
	int ret = 0, cookie;
	int count = args->queue_submits.count;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_group_submit");
	if (args->pad)
		return -EINVAL;

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	ret = PANTHOR_UOBJ_GET_ARRAY(pfile->ptdev, jobs_args, &args->queue_submits);
	if (ret)
		goto out_dev_exit;
	if (count != args->queue_submits.count) {
		drm_dbg(&pfile->ptdev->base,
			 "%s PANTHOR_UOBJ_GET_ARRAY unable to copy full array", __func__);
		ret = -EINVAL;
		goto out_free_jobs_args;
	}

	ret = panthor_submit_ctx_init(&ctx, file, args->queue_submits.count);
	if (ret)
		goto out_free_jobs_args;

	/* Create jobs and attach sync operations */
	for (u32 i = 0; i < args->queue_submits.count; i++) {
		struct drm_panthor_queue_submit *qsubmit = &jobs_args[i];
		struct drm_sched_job *job;

		job = panthor_job_create(pfile, args->group_handle, qsubmit,
					 file->client_id);
		if (IS_ERR(job)) {
			ret = PTR_ERR(job);
			goto out_cleanup_submit_ctx;
		}

		ret = panthor_submit_ctx_add_job(&ctx, i, job, &qsubmit->syncs);
		if (ret)
			goto out_cleanup_submit_ctx;
	}

	/*
	 * Collect signal operations on all jobs, such that each job can pick
	 * from it for its dependencies and update the fence to signal when the
	 * job is submitted.
	 */
	ret = panthor_submit_ctx_collect_jobs_signal_ops(&ctx);
	if (ret)
		goto out_cleanup_submit_ctx;

	/*
	 * We acquire/prepare revs on all jobs before proceeding with the
	 * dependency registration.
	 *
	 * This is solving two problems:
	 * 1. drm_sched_job_arm() and drm_sched_entity_push_job() must be
	 *    protected by a lock to make sure no concurrent access to the same
	 *    entity get interleaved, which would mess up with the fence seqno
	 *    ordering. Luckily, one of the resv being acquired is the VM resv,
	 *    and a scheduling entity is only bound to a single VM. As soon as
	 *    we acquire the VM resv, we should be safe.
	 * 2. Jobs might depend on fences that were issued by previous jobs in
	 *    the same batch, so we can't add dependencies on all jobs before
	 *    arming previous jobs and registering the fence to the signal
	 *    array, otherwise we might miss dependencies, or point to an
	 *    outdated fence.
	 */
	if (args->queue_submits.count > 0) {
		/* All jobs target the same group, so they also point to the same VM. */
		struct panthor_vm *vm = panthor_job_vm(ctx.jobs[0].job);

		drm_exec_until_all_locked(&ctx.exec) {
			ret = panthor_vm_prepare_mapped_bos_resvs(&ctx.exec, vm,
								  args->queue_submits.count);
		}

		if (ret)
			goto out_cleanup_submit_ctx;
	}

	/*
	 * Now that resvs are locked/prepared, we can iterate over each job to
	 * add the dependencies, arm the job fence, register the job fence to
	 * the signal array.
	 */
	ret = panthor_submit_ctx_add_deps_and_arm_jobs(&ctx, NULL);
	if (ret)
		goto out_cleanup_submit_ctx;

	/* Nothing can fail after that point, so we can make our job fences
	 * visible to the outside world. Push jobs and set the job fences to
	 * the resv slots we reserved.  This also pushes the fences to the
	 * syncobjs that are part of the signal array.
	 */
	panthor_submit_ctx_push_jobs(&ctx, panthor_job_update_resvs);

out_cleanup_submit_ctx:
	panthor_submit_ctx_cleanup(&ctx, panthor_job_put);

out_free_jobs_args:
	kvfree(jobs_args);

out_dev_exit:
	drm_dev_exit(cookie);
	return ret;
}

static int panthor_ioctl_group_destroy(struct drm_device *ddev, void *data,
				       struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_group_destroy *args = data;

	if (args->pad)
		return -EINVAL;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_group_destroy");
	return panthor_group_destroy(pfile, args->group_handle);
}

static int panthor_ioctl_group_create(struct drm_device *ddev, void *data,
				      struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_group_create *args = data;
	struct drm_panthor_queue_create *queue_args;
	int ret;
	int count = args->queues.count;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_group_create");
	if (!args->queues.count || args->queues.count > MAX_CS_PER_CSG)
		return -EINVAL;

	ret = PANTHOR_UOBJ_GET_ARRAY(pfile->ptdev, queue_args, &args->queues);
	if (ret)
		return ret;
	if (count != args->queues.count) {
		drm_dbg(&pfile->ptdev->base,
			 "%s PANTHOR_UOBJ_GET_ARRAY unable to copy full array", __func__);
		kvfree(queue_args);
		return -EINVAL;
	}

	ret = group_priority_permit(file, args->priority);
	if (ret)
		goto out;

	ret = panthor_group_create(pfile, args, queue_args);
	if (!ret)
		ret = PANTHOR_UOBJ_SET_ARRAY(&args->queues, queue_args);

out:
	kvfree(queue_args);
	return ret;
}

static int panthor_ioctl_group_get_state(struct drm_device *ddev, void *data,
					 struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_group_get_state *args = data;
	struct drm_panthor_queue_event *__free(kvfree) events = NULL;
	int ret;
	int count = args->faults.count;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_group_get_state");

	/* First call enumerates the faults. */
	if (!args->faults.count && !args->faults.array)
		return panthor_group_get_state(pfile, args, NULL, 0);

	ret = PANTHOR_UOBJ_GET_ARRAY(pfile->ptdev, events, &args->faults);
	if (ret)
		return ret;
	if (count != args->faults.count) {
		drm_dbg(&pfile->ptdev->base,
			 "%s PANTHOR_UOBJ_GET_ARRAY unable to copy full array", __func__);
		return -EINVAL;
	}

	ret = panthor_group_get_state(pfile, args, events, args->faults.count);
	if (!ret)
		ret = PANTHOR_UOBJ_SET_ARRAY(&args->faults, events);

	return ret;
}

static int panthor_ioctl_tiler_heap_create(struct drm_device *ddev, void *data,
					   struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_tiler_heap_create *args = data;
	struct panthor_heap_pool *pool;
	struct panthor_vm *vm;
	int ret;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_tiler_heap_create");
	vm = panthor_vm_pool_get_vm(pfile->vms, args->vm_id);
	if (!vm)
		return -EINVAL;
	trace_panthor_vm_generic_work_guard(pfile->ptdev, vm, "ioctl",
					    "panthor_ioctl_tiler_heap_create");

	pool = panthor_vm_get_heap_pool(vm, true);
	if (IS_ERR(pool)) {
		ret = PTR_ERR(pool);
		goto out_put_vm;
	}

	ret = panthor_heap_create(pool,
				  args->initial_chunk_count,
				  args->chunk_size,
				  args->max_chunks,
				  args->target_in_flight,
				  &args->tiler_heap_ctx_gpu_va,
				  &args->first_heap_chunk_gpu_va);
	if (ret < 0)
		goto out_put_heap_pool;

	/* Heap pools are per-VM. We combine the VM and HEAP id to make
	 * a unique heap handle.
	 */
	args->handle = (args->vm_id << 16) | ret;
	ret = 0;

out_put_heap_pool:
	panthor_heap_pool_put(pool);

out_put_vm:
	panthor_vm_put(vm);
	return ret;
}

static int panthor_ioctl_tiler_heap_destroy(struct drm_device *ddev, void *data,
					    struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_tiler_heap_destroy *args = data;
	struct panthor_heap_pool *pool;
	struct panthor_vm *vm;
	int ret;

	if (args->pad)
		return -EINVAL;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_tiler_heap_destroy");
	vm = panthor_vm_pool_get_vm(pfile->vms, args->handle >> 16);
	if (!vm)
		return -EINVAL;

	trace_panthor_vm_generic_work_guard(pfile->ptdev, vm, "ioctl",
					    "panthor_ioctl_tiler_heap_destroy");
	pool = panthor_vm_get_heap_pool(vm, false);
	if (IS_ERR(pool)) {
		ret = PTR_ERR(pool);
		goto out_put_vm;
	}

	ret = panthor_heap_destroy(pool, args->handle & GENMASK(15, 0));
	panthor_heap_pool_put(pool);

out_put_vm:
	panthor_vm_put(vm);
	return ret;
}

static int panthor_ioctl_vm_bind_async(struct drm_device *ddev,
				       struct drm_panthor_vm_bind *args,
				       struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_vm_bind_op *jobs_args __free(kvfree) = NULL;
	struct panthor_submit_ctx ctx;
	struct panthor_vm *vm __free(panthor_vm_put) =
		panthor_vm_pool_get_vm(pfile->vms, args->vm_id);
	int ret = 0;
	int count = args->ops.count;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_vm_bind_async");

	if (!vm)
		return -EINVAL;

	trace_panthor_vm_generic_work_guard(pfile->ptdev, vm, "ioctl",
					    "panthor_ioctl_vm_bind_async");
	ret = PANTHOR_UOBJ_GET_ARRAY(pfile->ptdev, jobs_args, &args->ops);
	if (ret)
		return ret;
	if (count != args->ops.count) {
		drm_dbg(&pfile->ptdev->base,
			"%s PANTHOR_UOBJ_GET_ARRAY unable to copy full array",
			__func__);
		return -EINVAL;
	}

	ret = panthor_submit_ctx_init(&ctx, file, args->ops.count);
	if (ret)
		return ret;

	for (u32 i = 0; i < args->ops.count; i++) {
		struct drm_panthor_vm_bind_op *op = &jobs_args[i];
		struct drm_sched_job *job;

		trace_panthor_vm_generic_work_begin(pfile->ptdev, vm, "ioctl", "ctx_add_job");
		job = panthor_vm_bind_job_create(file, vm, op);
		if (IS_ERR(job)) {
			ret = PTR_ERR(job);
			trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "ctx_add_job");
			goto out_cleanup_submit_ctx;
		}

		ret = panthor_submit_ctx_add_job(&ctx, i, job, &op->syncs);
		if (ret) {
			trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "ctx_add_job");
			goto out_cleanup_submit_ctx;
		}
		trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "ctx_add_job");
	}

	trace_panthor_vm_generic_work_begin(pfile->ptdev, vm, "ioctl", "collect_signal_ops");
	ret = panthor_submit_ctx_collect_jobs_signal_ops(&ctx);
	if (ret) {
		trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "collect_signal_ops");
		goto out_cleanup_submit_ctx;
	}
	trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "collect_signal_ops");

	/* Prepare reservation objects for each VM_BIND job. */
	trace_panthor_vm_generic_work_begin(pfile->ptdev, vm, "ioctl", "drm_exec_until_all_locked");
	drm_exec_until_all_locked(&ctx.exec) {
		for (u32 i = 0; i < ctx.job_count; i++) {
			ret = panthor_vm_bind_job_prepare_resvs(&ctx.exec, ctx.jobs[i].job);
			drm_exec_retry_on_contention(&ctx.exec);
			if (ret) {
				trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl",
								  "drm_exec_until_all_locked");
				goto out_cleanup_submit_ctx;
			}
		}
	}
	trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "drm_exec_until_all_locked");

	ret = panthor_submit_ctx_add_deps_and_arm_jobs(&ctx, NULL);
	if (ret)
		goto out_cleanup_submit_ctx;

	/* Nothing can fail after that point. */
	trace_panthor_vm_generic_work_begin(pfile->ptdev, vm, "ioctl", "push_jobs");
	panthor_submit_ctx_push_jobs(&ctx, panthor_vm_bind_job_update_resvs);
	trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "push_jobs");

out_cleanup_submit_ctx:
	panthor_submit_ctx_cleanup(&ctx, panthor_vm_bind_job_put);

	return ret;
}

static int panthor_ioctl_vm_bind_sync(struct drm_device *ddev,
				      struct drm_panthor_vm_bind *args,
				      struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_vm_bind_op *jobs_args __free(kvfree) = NULL;
	struct panthor_vm *vm __free(panthor_vm_put) =
		panthor_vm_pool_get_vm(pfile->vms, args->vm_id);
	int ret;
	int count = args->ops.count;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_vm_bind_sync");

	if (!vm)
		return -EINVAL;

	trace_panthor_vm_generic_work_guard(pfile->ptdev, vm, "ioctl",
					    "panthor_ioctl_vm_bind_sync");

	ret = PANTHOR_UOBJ_GET_ARRAY(pfile->ptdev, jobs_args, &args->ops);
	if (ret)
		return ret;

	for (u32 i = 0; i < args->ops.count; i++) {
		ret = panthor_vm_bind_exec_sync_op(file, vm, &jobs_args[i]);
		if (ret) {
			/* Update ops.count so the user knows where things failed. */
			args->ops.count = i;
			break;
		}
	}

	if (!ret && count != args->ops.count)
		ret = -EAGAIN;

	args->ops.array += args->ops.count * args->ops.stride;
	args->ops.count = count - args->ops.count;
	return ret;
}

#define PANTHOR_VM_BIND_FLAGS DRM_PANTHOR_VM_BIND_ASYNC

static int panthor_ioctl_vm_bind(struct drm_device *ddev, void *data,
				 struct drm_file *file)
{
	struct drm_panthor_vm_bind *args = data;
	int cookie, ret;

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	if (args->flags & DRM_PANTHOR_VM_BIND_ASYNC)
		ret = panthor_ioctl_vm_bind_async(ddev, args, file);
	else
		ret = panthor_ioctl_vm_bind_sync(ddev, args, file);

	drm_dev_exit(cookie);
	return ret;
}

static int panthor_ioctl_vm_get_state(struct drm_device *ddev, void *data,
				      struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_vm_get_state *args = data;
	struct panthor_vm *vm __free(panthor_vm_put) =
		panthor_vm_pool_get_vm(pfile->vms, args->vm_id);

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_vm_get_state");

	if (!vm)
		return -EINVAL;

	trace_panthor_vm_generic_work_guard(pfile->ptdev, vm, "ioctl",
					    "panthor_ioctl_vm_get_state");

	if (panthor_vm_is_unusable(vm))
		args->state = DRM_PANTHOR_VM_STATE_UNUSABLE;
	else
		args->state = DRM_PANTHOR_VM_STATE_USABLE;

	return 0;
}

static int panthor_ioctl_bo_set_label(struct drm_device *ddev, void *data,
				      struct drm_file *file)
{
	struct drm_panthor_bo_set_label *args = data;
	struct drm_gem_object *obj;
	const char *label = NULL;
	int ret = 0;

	if (args->pad)
		return -EINVAL;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;

	if (args->label) {
		label = strndup_user((const char __user *)(uintptr_t)args->label,
				     PANTHOR_BO_LABEL_MAXLEN);
		if (IS_ERR(label)) {
			ret = PTR_ERR(label);
			if (ret == -EINVAL)
				ret = -E2BIG;
			goto err_put_obj;
		}
	}

	/*
	 * We treat passing a label of length 0 and passing a NULL label
	 * differently, because even though they might seem conceptually
	 * similar, future uses of the BO label might expect a different
	 * behaviour in each case.
	 */
	panthor_gem_bo_set_label(obj, label);

err_put_obj:
	drm_gem_object_put(obj);

	return ret;
}

static int panthor_ioctl_set_user_mmio_offset(struct drm_device *ddev,
					      void *data, struct drm_file *file)
{
	struct drm_panthor_set_user_mmio_offset *args = data;
	struct panthor_file *pfile = file->driver_priv;

	if (args->offset != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT &&
	    args->offset != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT)
		return -EINVAL;

	WRITE_ONCE(pfile->user_mmio.offset, args->offset);
	return 0;
}

static int panthor_ioctl_bo_query_info(struct drm_device *ddev, void *data,
				       struct drm_file *file)
{
	struct drm_panthor_bo_query_info *args = data;
	struct panthor_gem_object *bo;
	struct drm_gem_object *obj;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;

	bo = to_panthor_bo(obj);
	args->pad = 0;
	args->create_flags = bo->flags;

	args->extra_flags = 0;
	if (drm_gem_is_imported(&bo->base))
		args->extra_flags |= DRM_PANTHOR_BO_IS_IMPORTED;

	drm_gem_object_put(obj);
	return 0;
}

static int panthor_ioctl_group_kick(struct drm_device *ddev, void *data,
				    struct drm_file *file)
{
	struct drm_panthor_group_kick *args = data;
	struct panthor_file *pfile = file->driver_priv;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl", "panthor_ioctl_group_kick");
	panthor_sched_kick(pfile, args->handle, args->queue_mask);

	return 0;
}

static int panthor_ioctl_xgs_queue_create(struct drm_device *ddev, void *data,
					  struct drm_file *file)
{
	struct drm_panthor_xgs_queue_create *args = data;
	struct panthor_file *pfile = file->driver_priv;
	struct panthor_vm *vm __free(panthor_vm_put) =
		panthor_vm_pool_get_vm(pfile->vms, args->vm_id);

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_xgs_queue_create");

	if (args->pad)
		return -EINVAL;

	if (!vm)
		return -EINVAL;

	return panthor_xgs_queue_create(pfile, vm, args->eventfd_sync_update, &args->handle);
}

static int panthor_ioctl_xgs_queue_destroy(struct drm_device *ddev, void *data,
					   struct drm_file *file)
{
	struct drm_panthor_xgs_queue_destroy *args = data;
	struct panthor_file *pfile = file->driver_priv;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_xgs_queue_destroy");

	if (args->pad)
		return -EINVAL;

	return panthor_xgs_queue_destroy(pfile, args->handle);
}

#define XGS_QUEUE_SUBMIT_FLAGS (DRM_PANTHOR_XGS_QUEUE_SUBMIT_ERROR_BARRIER_PRE | \
				DRM_PANTHOR_XGS_QUEUE_SUBMIT_ERROR_BARRIER_POST)

static int panthor_ioctl_xgs_queue_submit(struct drm_device *ddev, void *data,
					  struct drm_file *file)
{
	struct drm_panthor_xgs_queue_submit *args = data;
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_xgs_op *ops_args;
	struct panthor_xgs_queue *queue;
	struct panthor_submit_ctx ctx;
	struct drm_sched_job *job;
	struct panthor_vm *vm;
	int ret = -EINVAL;
	int count = args->ops.count;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "ioctl",
						"panthor_ioctl_xgs_queue_submit");

	if (args->flags & ~XGS_QUEUE_SUBMIT_FLAGS)
		return -EINVAL;

	if (args->ops.count) {
		ret = PANTHOR_UOBJ_GET_ARRAY(pfile->ptdev, ops_args, &args->ops);
		if (ret)
			return ret;
		if (count != args->ops.count) {
			drm_dbg(&pfile->ptdev->base,
				 "%s PANTHOR_UOBJ_GET_ARRAY unable to copy full array",
				 __func__);
			ret = -EINVAL;
			goto out_free_ops_args;
		}
	} else {
		ops_args = NULL;
	}

	queue = panthor_xgs_queue_pool_get_xgs_queue(pfile->xgs_queues, args->handle);
	if (!queue)
		goto out_free_ops_args;

	ret = panthor_submit_ctx_init(&ctx, file, 1);
	if (ret)
		goto out_put_queue;

	/* Create job object */
	job = panthor_xgs_job_create(queue, ops_args, args->ops.count, args->flags,
				     file->client_id);
	if (IS_ERR(job)) {
		ret = PTR_ERR(job);
		goto out_cleanup_submit_ctx;
	}

	/* handed over to the job object */
	ops_args = NULL;

	/* attach sync operations */
	ret = panthor_submit_ctx_add_job(&ctx, 0, job, &args->syncs);
	if (ret)
		goto out_cleanup_submit_ctx;

	/* Collect signal operations on all */
	trace_panthor_device_generic_work_begin(pfile->ptdev, "ioctl", "collect_signal_ops");
	ret = panthor_submit_ctx_collect_jobs_signal_ops(&ctx);
	if (ret) {
		trace_panthor_device_generic_work_end(pfile->ptdev, "ioctl", "collect_signal_ops");
		goto out_cleanup_submit_ctx;
	}
	trace_panthor_device_generic_work_end(pfile->ptdev, "ioctl", "collect_signal_ops");

	/* The group already have a VM ref, so we don't need to take an extra one */
	vm = panthor_xgs_queue_vm(queue);

	/* We acquire/prepare revs on the job */
	trace_panthor_vm_generic_work_begin(pfile->ptdev, vm, "ioctl", "drm_exec_until_all_locked");
	drm_exec_until_all_locked(&ctx.exec) {
		ret = panthor_vm_prepare_mapped_bos_resvs(&ctx.exec, vm, 1);
	}
	trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "drm_exec_until_all_locked");

	if (ret)
		goto out_cleanup_submit_ctx;

	/* Add deps, arm job fence and register the job fence to signal array */
	ret = panthor_submit_ctx_add_deps_and_arm_jobs(&ctx,
						       panthor_xgs_job_register_deps_fence_cb);
	if (ret)
		goto out_cleanup_submit_ctx;

	/* For all jobs that are ready to be submitted, start a FENCE_WAIT timer for any job
	 * that has dependencies and update job's queue FENCE_SIGNAL timer for any job with a
	 * signal operation.
	 */
	panthor_submit_ctx_add_xgs_fence_timeout(&ctx);

	/* Nothing can fail after that point */
	trace_panthor_vm_generic_work_begin(pfile->ptdev, vm, "ioctl", "push_jobs");
	panthor_submit_ctx_push_jobs(&ctx, panthor_xgs_job_update_resvs);
	trace_panthor_vm_generic_work_end(pfile->ptdev, vm, "ioctl", "push_jobs");

out_cleanup_submit_ctx:
	panthor_submit_ctx_cleanup(&ctx, panthor_xgs_job_put);
out_put_queue:
	panthor_xgs_queue_put(queue);
out_free_ops_args:
	kvfree(ops_args);

	return ret;
}

static int panthor_ioctl_sync_update(struct drm_device *ddev, void *data,
				     struct drm_file *file)
{
	struct drm_panthor_sync_update *args = data;
	struct panthor_device *ptdev = to_panthor_device(ddev);
	struct panthor_file *pfile = file->driver_priv;

	trace_panthor_device_generic_work_guard(ptdev, "ioctl", "panthor_ioctl_sync_update");

	if (args->pad)
		return -EINVAL;

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
	if (pm_runtime_get_if_in_use(ddev->dev) > 0) {
		/* All sync wait ops will be re-evaluated when we ding the global doorbell */
		gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);
		pm_runtime_put_autosuspend(ddev->dev);
	}
	panthor_sched_sync_update(pfile);
#else
	panthor_sched_sync_update_now(pfile);
#endif

	panthor_xgs_queue_pool_recheck(pfile);

	return 0;
}

#define perf_cmd(command) \
	({ \
		struct drm_panthor_perf_cmd_##command *command##_args __free(kvfree) = NULL; \
		int _ret = PANTHOR_UOBJ_GET(command##_args, args->size, args->pointer); \
		if (_ret) \
			return _ret; \
		return panthor_perf_session_##command(pfile, ptdev->perf, args->handle, \
				command##_args->user_data); \
	})

static int panthor_ioctl_perf_control(struct drm_device *ddev, void *data,
		struct drm_file *file)
{
	struct panthor_device *ptdev = to_panthor_device(ddev);
	struct panthor_file *pfile = file->driver_priv;
	struct drm_panthor_perf_control *args = data;
	int ret;

	trace_panthor_device_generic_work_guard(ptdev, "ioctl", "panthor_ioctl_perf_control");

	if (!args->pointer) {
		switch (args->cmd) {
		case DRM_PANTHOR_PERF_COMMAND_SETUP:
			args->size = sizeof(struct drm_panthor_perf_cmd_setup);
			return 0;

		case DRM_PANTHOR_PERF_COMMAND_TEARDOWN:
			args->size = 0;
			return 0;

		case DRM_PANTHOR_PERF_COMMAND_START:
			args->size = sizeof(struct drm_panthor_perf_cmd_start);
			return 0;

		case DRM_PANTHOR_PERF_COMMAND_STOP:
			args->size = sizeof(struct drm_panthor_perf_cmd_stop);
			return 0;

		case DRM_PANTHOR_PERF_COMMAND_SAMPLE:
			args->size = sizeof(struct drm_panthor_perf_cmd_sample);
			return 0;

		default:
			return -EINVAL;
		}
	}

	switch (args->cmd) {
	case DRM_PANTHOR_PERF_COMMAND_SETUP:
	{
		struct drm_panthor_perf_cmd_setup *setup_args __free(kvfree) = NULL;

		ret = PANTHOR_UOBJ_GET(setup_args, args->size, args->pointer);
		if (ret)
			return ret;

		return panthor_perf_session_setup(ptdev, ptdev->perf, setup_args, pfile);
	}
	case DRM_PANTHOR_PERF_COMMAND_TEARDOWN:
	{
		return panthor_perf_session_teardown(pfile, ptdev->perf, args->handle);
	}
	case DRM_PANTHOR_PERF_COMMAND_START:
	{
		perf_cmd(start);
	}
	case DRM_PANTHOR_PERF_COMMAND_STOP:
	{
		perf_cmd(stop);
	}
	case DRM_PANTHOR_PERF_COMMAND_SAMPLE:
	{
		perf_cmd(sample);
	}
	default:
		return -EINVAL;
	}
}


static int panthor_ioctl_bo_sync(struct drm_device *ddev, void *data,
				 struct drm_file *file)
{
	struct drm_panthor_bo_sync *args = data;
	struct drm_panthor_bo_sync_op *ops;
	struct drm_gem_object *obj;
	struct panthor_file *pfile = file->driver_priv;
	int count = args->ops.count;
	int ret;

	if (!args->ops.count)
		return 0;

	ret = PANTHOR_UOBJ_GET_ARRAY(pfile->ptdev, ops, &args->ops);
	if (ret)
		return ret;

	if (count != args->ops.count) {
		drm_dbg(&pfile->ptdev->base,
			 "%s PANTHOR_UOBJ_GET_ARRAY unable to copy full array", __func__);
		ret = -EINVAL;
		goto err_ops;
	}

	for (u32 i = 0; i < args->ops.count; i++) {
		if (!ops[i].handle) {
			ret = panthor_vm_sync_userptr(pfile, &ops[i]);
		} else {
			obj = drm_gem_object_lookup(file, ops[i].handle);
			if (!obj) {
				ret = -ENOENT;
				goto err_ops;
			}

			ret = panthor_gem_sync(obj, ops[i].type, ops[i].offset,
						ops[i].size);

			drm_gem_object_put(obj);
		}

		if (ret)
			goto err_ops;
	}

err_ops:
	kvfree(ops);

	return ret;
}

static int
panthor_open(struct drm_device *ddev, struct drm_file *file)
{
	struct panthor_device *ptdev = to_panthor_device(ddev);
	struct panthor_file *pfile;
	const struct cred *cred;
	int ret;

	trace_panthor_device_generic_work_guard(ptdev, "drm", "panthor_open");

	pfile = kzalloc(sizeof(*pfile), GFP_KERNEL);
	if (!pfile)
		return -ENOMEM;

	pfile->ptdev = ptdev;
	pfile->drm_file = file;
	get_task_comm(pfile->process_name, current->group_leader);

	mutex_init(&pfile->vm_create_lock);

	spin_lock_init(&pfile->mem_total_lock);
	pfile->mem_total = 0;

	cred = get_current_cred();
	pfile->aid = cred->euid.val;
	put_cred(cred);

	pfile->user_mmio.offset = DRM_PANTHOR_USER_MMIO_OFFSET;

#ifdef CONFIG_ARM64
	/*
	 * With 32-bit systems being limited by the 32-bit representation of
	 * mmap2's pgoffset field, we need to make the MMIO offset arch
	 * specific.
	 */
	if (test_tsk_thread_flag(current, TIF_32BIT))
		pfile->user_mmio.offset = DRM_PANTHOR_USER_MMIO_OFFSET_32BIT;
#endif

	ret = panthor_vm_pool_create(pfile);
	if (ret)
		goto err_free_file;

	ret = panthor_group_pool_create(pfile);
	if (ret)
		goto err_destroy_vm_pool;

	ret = panthor_xgs_queue_pool_create(pfile);
	if (ret)
		goto err_destroy_group_pool;

	file->driver_priv = pfile;

	trace_panthor_client_create(ptdev, pfile);

	return 0;

err_destroy_group_pool:
	panthor_group_pool_destroy(pfile);

err_destroy_vm_pool:
	panthor_vm_pool_destroy(pfile);

err_free_file:
	kfree(pfile);
	return ret;
}

static void
panthor_postclose(struct drm_device *ddev, struct drm_file *file)
{
	struct panthor_file *pfile = file->driver_priv;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "drm", "panthor_postclose");

	panthor_perf_session_destroy(pfile, pfile->ptdev->perf);
	panthor_group_pool_destroy(pfile);
	panthor_xgs_queue_pool_destroy(pfile);
	panthor_vm_pool_destroy(pfile);

	trace_panthor_client_destroy(pfile->ptdev, pfile);

	kfree(pfile);
}

static const struct drm_ioctl_desc panthor_drm_driver_ioctls[] = {
#define PANTHOR_IOCTL(n, func, flags) \
	DRM_IOCTL_DEF_DRV(PANTHOR_##n, panthor_ioctl_##func, flags)

	PANTHOR_IOCTL(DEV_QUERY, dev_query, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(VM_CREATE, vm_create, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(VM_DESTROY, vm_destroy, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(VM_BIND, vm_bind, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(VM_GET_STATE, vm_get_state, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(BO_CREATE, bo_create, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(BO_MMAP_OFFSET, bo_mmap_offset, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(GROUP_CREATE, group_create, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(GROUP_DESTROY, group_destroy, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(GROUP_GET_STATE, group_get_state, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(TILER_HEAP_CREATE, tiler_heap_create, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(TILER_HEAP_DESTROY, tiler_heap_destroy, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(GROUP_SUBMIT, group_submit, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(BO_SET_LABEL, bo_set_label, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(SET_USER_MMIO_OFFSET, set_user_mmio_offset, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(GROUP_KICK, group_kick, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(XGS_QUEUE_CREATE, xgs_queue_create, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(XGS_QUEUE_DESTROY, xgs_queue_destroy, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(XGS_QUEUE_SUBMIT, xgs_queue_submit, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(SYNC_UPDATE, sync_update, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(PERF_CONTROL, perf_control, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(BO_SYNC, bo_sync, DRM_RENDER_ALLOW),
	PANTHOR_IOCTL(BO_QUERY_INFO, bo_query_info, DRM_RENDER_ALLOW),
};

static int panthor_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct drm_file *file = filp->private_data;
	struct panthor_file *pfile = file->driver_priv;
	u64 offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
	u64 user_mmio_offset;
	int ret, cookie;

	trace_panthor_device_generic_work_guard(pfile->ptdev, "drm", "panthor_mmap");

	if (!drm_dev_enter(file->minor->dev, &cookie))
		return -ENODEV;

	/* Adjust the user MMIO offset to match the offset used kernel side.
	 * We use a local variable with a READ_ONCE() here to make sure
	 * the user_mmio_offset we use for the is_user_mmio_mapping() check
	 * hasn't changed when we do the offset adjustment.
	 */
	user_mmio_offset = READ_ONCE(pfile->user_mmio.offset);
	if (offset >= user_mmio_offset) {
		offset -= user_mmio_offset;
		offset += DRM_PANTHOR_USER_MMIO_OFFSET;
		vma->vm_pgoff = offset >> PAGE_SHIFT;
		ret = panthor_device_mmap_io(pfile, vma);
	} else {
		ret = drm_gem_mmap(filp, vma);
	}

	drm_dev_exit(cookie);
	return ret;
}

static size_t get_va_alignment(struct panthor_device *ptdev, unsigned long len)
{
	u32 block_size = panthor_vm_l2_entry_span(panthor_fw_vm(ptdev));

	if ((block_size == SZ_32M) && (len >= SZ_32M))
		return SZ_32M;

	if (len >= SZ_2M)
		return SZ_2M;

	return 0;
}

static unsigned long panthor_get_unmapped_area(struct file *filp,
					       unsigned long uaddr, unsigned long len,
					       unsigned long pgoff, unsigned long flags)
{
	struct drm_file *file = filp->private_data;
	struct panthor_file *pfile = file->driver_priv;
	struct vm_unmapped_area_info info = {};
	unsigned long high_limit = arch_get_mmap_base(uaddr, current->mm->mmap_base);
	size_t alignment;
	unsigned long va;

	/* If address value is zero, then switch to the original behavior */
	if (!uaddr || (flags & MAP_FIXED))
		return mm_get_unmapped_area(current->mm, filp, uaddr, len, pgoff, flags);

	/* uaddr is supposed to convey the end of GPU virtual memory zone where GPU VA == CPU VA */
	if (uaddr > pfile->user_va_range)
		return -EINVAL;

	alignment = get_va_alignment(pfile->ptdev, len);
	if (alignment) {
		info.align_offset = alignment;
		info.align_mask = alignment - 1;
	}
	info.flags = VM_UNMAPPED_AREA_TOPDOWN;
	info.length = len;
	info.low_limit = PAGE_SIZE;
	info.high_limit = min_t(unsigned long, high_limit, uaddr);

	va = vm_unmapped_area(&info);
	if (IS_ERR_VALUE(va) && alignment == SZ_32M) {
		/* Retry with 2M alignment which can also allow better performance. */
		info.align_offset = SZ_2M;
		info.align_mask = SZ_2M - 1;
		va = vm_unmapped_area(&info);
	}

	return va;
}

static void panthor_gpu_show_fdinfo(struct panthor_device *ptdev,
				    struct panthor_file *pfile,
				    struct drm_printer *p)
{
	if (ptdev->profile_mask & PANTHOR_DEVICE_PROFILING_ALL)
		panthor_fdinfo_gather_group_samples(pfile);

	if (ptdev->profile_mask & PANTHOR_DEVICE_PROFILING_TIMESTAMP) {
#ifdef CONFIG_ARM_ARCH_TIMER
		drm_printf(p, "drm-engine-panthor:\t%llu ns\n",
			   DIV_ROUND_UP_ULL((pfile->stats.time * NSEC_PER_SEC),
					    arch_timer_get_cntfrq()));
#endif
	}
	if (ptdev->profile_mask & PANTHOR_DEVICE_PROFILING_CYCLES)
		drm_printf(p, "drm-cycles-panthor:\t%llu\n", pfile->stats.cycles);

	drm_printf(p, "drm-maxfreq-panthor:\t%lu Hz\n", ptdev->fast_rate);
	drm_printf(p, "drm-curfreq-panthor:\t%lu Hz\n", ptdev->current_frequency);
}

static void panthor_show_internal_memory_stats(struct drm_printer *p, struct drm_file *file)
{
	char *drv_name = file->minor->dev->driver->name;
	struct panthor_file *pfile = file->driver_priv;
	struct drm_memory_stats stats = {0};

	panthor_fdinfo_gather_group_mem_info(pfile, &stats);
	panthor_vm_heaps_sizes(pfile, &stats);

	drm_fdinfo_print_size(p, drv_name, "resident", "memory", stats.resident);
	drm_fdinfo_print_size(p, drv_name, "active", "memory", stats.active);
}

static void panthor_show_fdinfo(struct drm_printer *p, struct drm_file *file)
{
	struct drm_device *dev = file->minor->dev;
	struct panthor_device *ptdev = to_panthor_device(dev);

	panthor_gpu_show_fdinfo(ptdev, file->driver_priv, p);
	panthor_show_internal_memory_stats(p, file);

	drm_show_memory_stats(p, file);
}

static const struct file_operations panthor_drm_driver_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = panthor_mmap,
	.show_fdinfo = drm_show_fdinfo,
	.get_unmapped_area = panthor_get_unmapped_area,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};

#ifdef CONFIG_DEBUG_FS
static int reset_set(void *data, u64 value)
{
	struct panthor_device *ptdev =
		container_of(data, struct panthor_device, base);
	int ret;

	ret = panthor_device_resume_and_get(ptdev);
	if (ret)
		return ret;

	if (value > 0)
		panthor_device_schedule_reset(ptdev);

	flush_work(&ptdev->reset.work);

	pm_runtime_put(ptdev->base.dev);

	return 0;
}

DEFINE_DEBUGFS_ATTRIBUTE(panthor_debugfs_reset_fops, NULL, reset_set, "%llx");

static void panthor_debugfs_init(struct drm_minor *minor)
{
	panthor_mmu_debugfs_init(minor);
	panthor_fw_debugfs_init(minor);
	panthor_gem_debugfs_init(minor);
	panthor_pwr_debugfs_init(minor);
	panthor_sched_debugfs_init(minor);

	debugfs_create_file("reset", 0200, minor->debugfs_root,
			    minor->dev, &panthor_debugfs_reset_fops);
}
#endif

/*
 * PanCSF driver version:
 * - 1.0 - initial interface
 * - 1.1 - adds DEV_QUERY_TIMESTAMP_INFO query
 * - 1.2 - adds DEV_QUERY_GROUP_PRIORITIES_INFO query
 *       - adds PANTHOR_GROUP_PRIORITY_REALTIME priority
 * - 1.3 - adds DRM_PANTHOR_GROUP_STATE_INNOCENT flag
 * - 1.4 - adds DRM_IOCTL_PANTHOR_BO_SET_LABEL ioctl
 * - 1.5 - adds DRM_PANTHOR_SET_USER_MMIO_OFFSET ioctl
 * - 1.6 - enables GLB_COUNTER_EN
 * - 1.7 - adds DRM_PANTHOR_BO_WB_MMAP flag
 *	 - adds DRM_IOCTL_PANTHOR_BO_SYNC ioctl
 *	 - adds DRM_IOCTL_PANTHOR_BO_QUERY_INFO ioctl
 *	 - adds drm_panthor_gpu_info::selected_coherency
 * - adds user submission path
 * - extend csif_info with version and features fields
 * - add instr_info to DEV_QUERY
 * - add CS trace buffer support
 * - add Neural Accelerator support
 * - add FW-space sync object memory support
 * - add alloc-on-fault BOs
 * - 1.8 - extends DEV_QUERY_TIMESTAMP_INFO with flags
 */
/*       - adds drm_panthor_gpu_info::max_shader_count */
/*       - adds drm_panthor_gpu_info::max_nx_count */
static const struct drm_driver panthor_drm_driver = {
	.driver_features = DRIVER_RENDER | DRIVER_GEM | DRIVER_SYNCOBJ |
			   DRIVER_SYNCOBJ_TIMELINE | DRIVER_GEM_GPUVA,
	.open = panthor_open,
	.postclose = panthor_postclose,
	.show_fdinfo = panthor_show_fdinfo,
	.ioctls = panthor_drm_driver_ioctls,
	.num_ioctls = ARRAY_SIZE(panthor_drm_driver_ioctls),
	.fops = &panthor_drm_driver_fops,
	.name = "panthor",
	.desc = "Panthor DRM driver",
	.major = 1,
	.minor = 8,
	.gem_prime_import_sg_table = panthor_gem_prime_import_sg_table,
	.gem_prime_import = panthor_gem_prime_import,
#ifdef CONFIG_DEBUG_FS
	.debugfs_init = panthor_debugfs_init,
#endif
};

DEFINE_MUTEX(panthor_global_device_mutex);
LIST_HEAD(panthor_global_device_list);

static int panthor_probe(struct platform_device *pdev)
{
	struct panthor_device *ptdev;
	int ret;

	ret = panthor_of_parse_deps(pdev);
	if (ret)
		return ret;

	ptdev = devm_drm_dev_alloc(&pdev->dev, &panthor_drm_driver,
				   struct panthor_device, base);
	if (IS_ERR(ptdev))
		return -ENOMEM;

	platform_set_drvdata(pdev, ptdev);

	ret = panthor_device_init(ptdev);
	if (ret)
		return ret;

	guard(mutex)(&panthor_global_device_mutex);
	list_add(&ptdev->device_list, &panthor_global_device_list);

	panthor_device_post_init(ptdev);

	return 0;
}

static void panthor_remove(struct platform_device *pdev)
{
	struct panthor_device *ptdev = platform_get_drvdata(pdev);

	scoped_guard(mutex, &panthor_global_device_mutex)
		list_del(&ptdev->device_list);

	panthor_device_unplug(ptdev);
}

static ssize_t progress_timeout_kcycles_show(struct device *dev, struct device_attribute *attr,
	char *buf)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	return sysfs_emit(buf, "%u\n", glb_iface->input->progress_timer);
}

static ssize_t progress_timeout_kcycles_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	u32 value;

	int ret = kstrtou32(buf, 0, &value);

	if (ret)
		return ret;

	ret = panthor_sched_progress_timeout_kcycles_store(ptdev, value);
	if (ret)
		return ret;

	return count;
}

static ssize_t idle_hysteresis_ns_show(struct device *dev, struct device_attribute *attr,
	char *buf)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	return sysfs_emit(buf, "%llu\n", glb_iface->input_idle_timer.value_ns);
}

static ssize_t idle_hysteresis_ns_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	u64 value;
	int ret;

	if (panthor_device_reset_is_pending(ptdev)) {
		dev_warn(dev, "Attempting to set 'idle_hysteresis_ns' value while device reset is pending.\n");
		return -EAGAIN;
	}

	ret = kstrtou64(buf, 0, &value);

	if (ret)
		return ret;

	ret = panthor_fw_glb_iface_input_idle_timer_set_ns(ptdev, value);
	if (ret)
		return ret;

	return count;
}

static ssize_t profiling_show(struct device *dev,
			      struct device_attribute *attr,
			      char *buf)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", ptdev->profile_mask);
}

static ssize_t profiling_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t len)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	u32 value;
	int err;

	err = kstrtou32(buf, 0, &value);
	if (err)
		return err;

	if ((value & ~PANTHOR_DEVICE_PROFILING_ALL) != 0)
		return -EINVAL;

	ptdev->profile_mask = value;

	return len;
}

static ssize_t pwroff_timer_us_show(struct device *dev, struct device_attribute *attr,
	char *buf)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	return sysfs_emit(buf, "%llu\n", glb_iface->pwroff_timer_us);
}

static ssize_t pwroff_timer_us_store(struct device *dev, struct device_attribute *attr,
	const char *buf, size_t count)
{
	struct panthor_device *ptdev = dev_get_drvdata(dev);
	u64 value;
	int ret = kstrtou64(buf, 0, &value);

	if (!ret)
		ret = panthor_sched_set_pwroff_timer_us(ptdev, value);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(progress_timeout_kcycles);
static DEVICE_ATTR_RW(idle_hysteresis_ns);
static DEVICE_ATTR_RW(pwroff_timer_us);
static DEVICE_ATTR_RW(profiling);

static struct attribute *panthor_device_attrs[] = {
	&dev_attr_progress_timeout_kcycles.attr,
	&dev_attr_idle_hysteresis_ns.attr,
	&dev_attr_pwroff_timer_us.attr,
	&dev_attr_profiling.attr,
	NULL
};

ATTRIBUTE_GROUPS(panthor_device);

static const struct of_device_id dt_match[] = {
	{ .compatible = "rockchip,rk3588-mali" },
	{ .compatible = "arm,mali-valhall-csf" },
	{ .compatible = "arm,mali-gen5-am" },
	{}
};
MODULE_DEVICE_TABLE(of, dt_match);

static const struct dev_pm_ops panthor_pm_ops = {
	.prepare = panthor_device_prepare,
	.complete = panthor_device_complete,
	.suspend = panthor_device_suspend,
	.resume = panthor_device_resume,
	.runtime_suspend = panthor_device_runtime_suspend,
	.runtime_resume = panthor_device_runtime_resume,
	.runtime_idle = panthor_device_runtime_idle,
};

static struct platform_driver panthor_driver = {
	.probe = panthor_probe,
	.remove = panthor_remove,
	.driver = {
		.name = "panthor",
		.pm = pm_ptr(&panthor_pm_ops),
		.of_match_table = dt_match,
		.dev_groups = panthor_device_groups,
	},
};

/*
 * Workqueue used to cleanup stuff.
 *
 * We create a dedicated workqueue so we can drain on unplug and
 * make sure all resources are freed before the module is unloaded.
 */
struct workqueue_struct *panthor_cleanup_wq;

static int __init panthor_init(void)
{
	int ret;

	panthor_cleanup_wq = alloc_workqueue("panthor-cleanup", WQ_UNBOUND, 0);
	if (!panthor_cleanup_wq) {
		pr_err("panthor: Failed to allocate the workqueues");
		return -ENOMEM;
	}

	ret = platform_driver_register(&panthor_driver);
	if (ret)
		goto err_destroy_cleanup_wq;

	return 0;

err_destroy_cleanup_wq:
	destroy_workqueue(panthor_cleanup_wq);

	return ret;
}
module_init(panthor_init);

static void __exit panthor_exit(void)
{
	platform_driver_unregister(&panthor_driver);
	destroy_workqueue(panthor_cleanup_wq);

	scoped_guard(mutex, &panthor_global_device_mutex)
		WARN_ON(!list_empty(&panthor_global_device_list));

	panthor_mmu_pt_cache_fini();
}
module_exit(panthor_exit);

MODULE_AUTHOR("Panthor Project Developers");
MODULE_DESCRIPTION("Panthor DRM Driver");
MODULE_LICENSE("Dual MIT/GPL");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_IMPORT_NS("DMA_BUF_HEAP");
MODULE_IMPORT_NS("IOMMUFD");

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/mocks/panthor_mock_drv.c"
#endif
