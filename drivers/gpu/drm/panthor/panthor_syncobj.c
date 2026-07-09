// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/iosys-map.h>

#include "panthor_device.h"
#include "panthor_fw.h"
#include "panthor_gem.h"
#include "panthor_mmu.h"
#include "panthor_sched_common.h"
#include "panthor_syncobj.h"

/**
 * struct panthor_syncobj_32b - 32-bit FW synchronization object
 */
struct panthor_syncobj_32b {
	/** @value: Value field. */
	u32 value;

	/**
	 * @error: Error status.
	 *
	 * Not zero on failure.
	 */
	u32 error;
};

/**
 * struct panthor_syncobj_64b - 64-bit FW synchronization object
 */
struct panthor_syncobj_64b {
	/** @value: Value field. */
	u64 value;

	/**
	 * @error: Error status.
	 *
	 * Not zero on failure.
	 */
	u32 error;

	/** @pad: MBZ. */
	u32 pad;
};

struct panthor_syncobj {
	/** @bo: Buffer object holding the synchronization object. */
	struct drm_gem_object *bo;

	/**
	 * @kmap: Kernel mapping of the buffer object holding the
	 * synchronization object.
	 */
	void *kmap;

	/** @ptr: CPU ptr to synchronization object */
	union {
		struct panthor_syncobj_64b sync64;
		struct panthor_syncobj_32b sync32;
	} *ptr;

	/** @sync64: true for 64-bit synchronization object, otherwise 32-bit */
	bool sync64;
};

struct panthor_syncobj *panthor_syncobj_create(struct panthor_device *ptdev,
					       struct panthor_vm *vm, u64 gpu_va,
					       bool sync64)
{
	struct panthor_gem_object *bo;
	u64 bo_offset;
	struct iosys_map map;
	struct panthor_syncobj *syncobj;
	int err;
	const size_t syncobj_size = sync64 ? sizeof(struct panthor_syncobj_64b) :
				       sizeof(struct panthor_syncobj_32b);

	syncobj = kzalloc(sizeof(*syncobj), GFP_KERNEL);
	if (!syncobj) {
		err = -ENOMEM;
		goto err;
	}

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
	/**
	 * Value received from userspace is actually an offset.
	 * This needs to be converted to a sync GPU VA.
	 */
	gpu_va = panthor_vm_get_sync_bo_gpu_va(vm, gpu_va);
	bo = panthor_vm_get_bo_for_va(panthor_fw_vm(ptdev), gpu_va, &bo_offset);
#else
	bo = panthor_vm_get_bo_for_va(vm, gpu_va, &bo_offset);
#endif

	if (IS_ERR_OR_NULL(bo)) {
		drm_err(&ptdev->base, "Attempting to create a syncobj with an invalid BO");
		err = -EINVAL;
		goto err_free_syncobj;
	}

	syncobj->bo = &bo->base;

	if (bo_offset + syncobj_size > bo->base.size) {
		drm_err(&ptdev->base, "syncobj goes outside of BO!");
		err = -EINVAL;
		goto err_put_gem_object;
	}

	if (!IS_ALIGNED(bo_offset, syncobj_size)) {
		drm_err(&ptdev->base, "syncobj offset is not aligned to %zu bytes!", syncobj_size);
		err = -EINVAL;
		goto err_put_gem_object;
	}

	err = drm_gem_vmap(syncobj->bo, &map);
	if (err) {
		drm_err(&ptdev->base, "drm_gem_vmap failed: %d", err);
		goto err_put_gem_object;
	}

	syncobj->kmap = map.vaddr;
	syncobj->ptr = syncobj->kmap + bo_offset;
	syncobj->sync64 = sync64;

	return syncobj;

err_put_gem_object:
	drm_gem_object_put(syncobj->bo);
err_free_syncobj:
	kfree(syncobj);
err:
	return ERR_PTR(err);
}

void panthor_syncobj_release(struct panthor_syncobj *syncobj)
{
	if (syncobj) {
		struct iosys_map map = IOSYS_MAP_INIT_VADDR(syncobj->kmap);

		drm_gem_vunmap(syncobj->bo, &map);
		drm_gem_object_put(syncobj->bo);
		kfree(syncobj);
	}
}

u64 panthor_syncobj_get_value(struct panthor_syncobj *syncobj)
{
	/* Make sure the CPU caches are invalidated before the seqno is read.
	 * drm_gem_shmem_sync() is a NOP if map_wc=true, so no need to check
	 * it here.
	 */
	panthor_gem_sync(syncobj->bo, DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE,
			 (uintptr_t)syncobj->ptr - (uintptr_t)syncobj->kmap,
			 syncobj->sync64 ? sizeof(struct panthor_syncobj_64b) :
					   sizeof(struct panthor_syncobj_32b));

	return syncobj->sync64 ?
		syncobj->ptr->sync64.value :
		syncobj->ptr->sync32.value;
}

u32 panthor_syncobj_get_error(struct panthor_syncobj *syncobj)
{
	/* Make sure the CPU caches are invalidated before the seqno is read.
	 * drm_gem_shmem_sync() is a NOP if map_wc=true, so no need to check
	 * it here.
	 */
	panthor_gem_sync(syncobj->bo, DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE,
			 (uintptr_t)syncobj->ptr - (uintptr_t)syncobj->kmap,
			 syncobj->sync64 ? sizeof(struct panthor_syncobj_64b) :
					   sizeof(struct panthor_syncobj_32b));

	return syncobj->sync64 ?
		syncobj->ptr->sync64.error :
		syncobj->ptr->sync32.error;
}


void panthor_syncobj_get_dump_info(struct panthor_syncobj *syncobj,
				   struct panthor_syncobj_dump_info *info)
{
	if (!info)
		return;

	*info = (struct panthor_syncobj_dump_info) {};
	if (!syncobj)
		return;

	info->bo_offset = (uintptr_t)syncobj->ptr - (uintptr_t)syncobj->kmap;
	info->sync64 = syncobj->sync64;
}

void panthor_syncobj_signal(struct panthor_syncobj *syncobj, u64 value)
{
	if (syncobj->sync64)
		syncobj->ptr->sync64.value = value;
	else
		syncobj->ptr->sync32.value = (u32)value;
}

void panthor_syncobj_signal_with_error(struct panthor_syncobj *syncobj, u64 value, u32 error)
{
	if (syncobj->sync64) {
		syncobj->ptr->sync64.value = value;
		syncobj->ptr->sync64.error = error;
	} else {
		syncobj->ptr->sync32.value = (u32)value;
		syncobj->ptr->sync32.error = error;
	}
}

u64 panthor_syncobj_ptr64_get_value(void *syncobj_ptr)
{
	struct panthor_syncobj_64b *syncobj = syncobj_ptr;

	return syncobj->value;
}

void panthor_syncobj_ptr64_signal_with_error(void *syncobj_ptr, u64 value, u32 error)
{
	struct panthor_syncobj_64b *syncobj = syncobj_ptr;

	syncobj->value = value;
	syncobj->error = error;
}
