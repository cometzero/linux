// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/iosys-map.h>
#include <linux/rwsem.h>
#include <linux/shmem_fs.h>
#include <linux/idr.h>

#include <drm/panthor_drm.h>

#include "panthor_device.h"
#include "panthor_gem.h"
#include "panthor_gpu.h"
#include "panthor_heap.h"
#include "panthor_hw.h"
#include "panthor_mmu.h"
#include "panthor_props.h"
#include "panthor_regs.h"
#include "panthor_trace.h"

/*
 * The GPU heap context is an opaque structure used by the GPU to track the
 * heap allocations. The driver should only touch it to initialize it (zero all
 * fields). Because the CPU and GPU can both access this structure it is
 * required to be GPU cache line aligned.
 */
#define HEAP_CONTEXT_SIZE	32

static DEFINE_IDA(panthor_heap_ida);

/**
 * struct panthor_heap_chunk_header - Heap chunk header
 */
struct panthor_heap_chunk_header {
	/**
	 * @next: Next heap chunk in the list.
	 *
	 * This is a GPU VA.
	 */
	u64 next;

	/** @unknown: MBZ. */
	u32 unknown[14];
};

/**
 * struct panthor_heap_chunk - Structure used to keep track of allocated heap chunks.
 */
struct panthor_heap_chunk {
	/** @node: Used to insert the heap chunk in panthor_heap::chunks. */
	struct list_head node;

	/** @bo: Buffer object backing the heap chunk. */
	struct panthor_kernel_bo *bo;

	/** @purged: true if the heap chunk is removed from panthor_heap::chunks */
	bool purged;
};

/**
 * struct panthor_heap - Structure used to manage tiler heap contexts.
 */
struct panthor_heap {
	/** @chunks: List containing all heap chunks allocated so far. */
	struct list_head chunks;

	/** @lock: Lock protecting insertion in the chunks list. */
	struct mutex lock;

	/** @chunk_size: Size of each chunk. */
	u32 chunk_size;

	/** @max_chunks: Maximum number of chunks. */
	u32 max_chunks;

	/**
	 * @target_in_flight: Number of in-flight render passes after which
	 * we'd let the FW wait for fragment job to finish instead of allocating new chunks.
	 */
	u32 target_in_flight;

	/** @chunk_count: Number of heap chunks currently allocated. */
	u32 chunk_count;

	/** @id: Integer to uniquely identify panthor_heaps. */
	unsigned int id;
};

#define MAX_HEAPS_PER_POOL    128

/*
 * Mark added on an entry of heap pool Xarray to identify if the heap has been
 * fully initialized and can be accessed elsewhere in the driver code.
 */
#define HEAP_REGISTERED XA_MARK_1

/**
 * struct panthor_heap_pool - Pool of heap contexts
 *
 * The pool is attached to a panthor_file and can't be shared across processes.
 */
struct panthor_heap_pool {
	/** @refcount: Reference count. */
	struct kref refcount;

	/** @ptdev: Device. */
	struct panthor_device *ptdev;

	/** @vm: VM this pool is bound to. */
	struct panthor_vm *vm;

	/** @lock: Lock protecting access to @xa. */
	struct rw_semaphore lock;

	/** @xa: Array storing panthor_heap objects. */
	struct xarray xa;

	/** @gpu_contexts: Buffer object containing the GPU heap contexts. */
	struct panthor_kernel_bo *gpu_contexts;

	/** @heap_purge_list: List of unmapped heap chunks */
	struct list_head heap_purge_list;

	/** @heap_purge_lock: Mutex lock protecting the heap_purge_list */
	struct mutex heap_purge_lock;

	/**
	 * @heap_purge_work: Workqueue that traverses the heap_purge_list and destroys
	 * the kernel buffer object of each heap chunk in the list.
	 */
	struct work_struct heap_purge_work;

	/** @size: Size of all chunks across all heaps in the pool. */
	atomic_t size;
};

static int panthor_heap_ctx_stride(struct panthor_device *ptdev)
{
	return ALIGN(HEAP_CONTEXT_SIZE, ptdev->props->l2_line_size);
}

static int panthor_get_heap_ctx_offset(struct panthor_heap_pool *pool, int id)
{
	return panthor_heap_ctx_stride(pool->ptdev) * id;
}

static void *panthor_get_heap_ctx(struct panthor_heap_pool *pool, int id)
{
	return pool->gpu_contexts->kmap +
	       panthor_get_heap_ctx_offset(pool, id);
}

static u64 panthor_get_heap_ctx_phys(struct panthor_heap_pool *pool, int id)
{
	u32 offset_in_bytes = panthor_get_heap_ctx_offset(pool, id);
	u32 offset_within_page = offset_in_bytes & ~PAGE_MASK;
	u32 page_index = offset_in_bytes >> PAGE_SHIFT;
	u64 heap_ctx_phys =
		page_to_phys(to_panthor_bo(pool->gpu_contexts->obj)->backing.pages[page_index]);

	return heap_ctx_phys + offset_within_page;
}

static void free_purged_chunks(struct panthor_heap_pool *pool)
{
	if (!pool->ptdev->heap_purge_enabled)
		return;

	mutex_lock(&pool->heap_purge_lock);
	while (!list_empty(&pool->heap_purge_list)) {
		struct panthor_heap_chunk *chunk =
			list_first_entry(&pool->heap_purge_list,
					 struct panthor_heap_chunk,
					 node);
		list_del(&chunk->node);
		mutex_unlock(&pool->heap_purge_lock);

		if (likely(chunk->purged)) {
			panthor_vm_unlink_purged_kbo(chunk->bo);
			drm_gem_object_put(chunk->bo->obj);
			kfree(chunk->bo);
		} else {
			panthor_kernel_bo_destroy(chunk->bo);
		}
		kfree(chunk);

		mutex_lock(&pool->heap_purge_lock);
	}
	mutex_unlock(&pool->heap_purge_lock);
}

static void free_purged_chunks_work(struct work_struct *work)
{
	struct panthor_heap_pool *pool = container_of(work, struct panthor_heap_pool,
						      heap_purge_work);

	free_purged_chunks(pool);
}

static int free_chunk(struct panthor_heap_pool *pool,
		      struct panthor_heap *heap, u64 chunk_gpu_va,
		      u64 *chunk_hdr_val)
{
	struct panthor_heap_chunk *chunk, *tmp, *removed = NULL;
	int ret = -EINVAL;

	mutex_lock(&heap->lock);
	list_for_each_entry_safe(chunk, tmp, &heap->chunks, node) {
		if (panthor_kernel_bo_gpuva(chunk->bo) == chunk_gpu_va) {
			removed = chunk;
			list_del(&chunk->node);
			heap->chunk_count--;
			break;
		}
	}
	mutex_unlock(&heap->lock);

	if (removed) {
		struct panthor_device *ptdev = removed->bo->ptdev;
		struct drm_gem_object *obj = removed->bo->obj;
		struct panthor_gem_object *pobj = to_panthor_bo(obj);

		if (chunk_hdr_val) {
			u64 chunk_phys = page_to_phys(pobj->backing.pages[0]);

			ret = panthor_gpu_pa_range_flush_caches(ptdev, chunk_phys, 8,
								CACHE_CLEAN | CACHE_INV,
								true, false, false);
			if (ret) {
				guard(mutex)(&heap->lock);
				/* Can't free the chunk due to error, add it back to the list */
				list_add(&removed->node, &heap->chunks);
				heap->chunk_count++;
				return ret;
			}

			*chunk_hdr_val = *((u64 *)removed->bo->kmap);
		}

		trace_panthor_tiler_heap_free_chunk(pool->ptdev, pool->vm,
						    heap->id, chunk->bo);

		if (likely(dma_resv_trylock(obj->resv))) {
			panthor_kernel_bo_vunmap_locked(removed->bo);
			panthor_vm_unmap_pages_direct(pobj->exclusive_vm, chunk_gpu_va,
						      heap->chunk_size);

			drm_WARN_ON_ONCE(&ptdev->base, refcount_read(&pobj->backing.pin_count));
			panthor_gem_dev_map_cleanup_locked(pobj);
			panthor_gem_backing_cleanup_locked(pobj);
			mutex_lock(&obj->gpuva.lock);
			panthor_gem_update_reclaim_state_locked(pobj, NULL);
			mutex_unlock(&obj->gpuva.lock);

			/* Our goal here is to return as much of the memory as
			 * is possible back to the system as we are called from OOM.
			 * To do this we must instruct the shmfs to drop all of its
			 * backing pages, *now*.
			 */
			shmem_truncate_range(file_inode(obj->filp), 0, (loff_t)-1);

			invalidate_mapping_pages(file_inode(obj->filp)->i_mapping, 0, (loff_t)-1);
			dma_resv_unlock(obj->resv);

			removed->purged = true;
			ret = 0;
		}

		scoped_guard(mutex, &pool->heap_purge_lock)
			list_add(&chunk->node, &pool->heap_purge_list);
	}

	return ret;
}

static u32 free_chunks_in_free_list(struct panthor_heap_pool *pool,
				    struct panthor_heap *heap,
				    unsigned long heap_id)
{
	u32 freed_chunks = 0;
	u64 *heap_ctx = panthor_get_heap_ctx(pool, heap_id);
	u64 chunk_gpu_va;
	u64 chunk_hdr_val;
	u64 heap_ctx_phys = panthor_get_heap_ctx_phys(pool, heap_id);
	int ret = 0;

	ret = panthor_gpu_pa_range_flush_caches(pool->ptdev, heap_ctx_phys, 8,
						CACHE_CLEAN | CACHE_INV,
						true, false, false);
	if (ret)
		return freed_chunks;

	/* Extract the first chunk address from the context's free_list_head */
	chunk_hdr_val = *heap_ctx;
	chunk_gpu_va = chunk_hdr_val & GENMASK_ULL(63, 12);

	while (chunk_gpu_va) {
		ret = free_chunk(pool, heap, chunk_gpu_va, &chunk_hdr_val);
		if (ret)
			break;

		freed_chunks++;
		/* extract the next chunk address */
		chunk_gpu_va = chunk_hdr_val & GENMASK_ULL(63, 12);
	}

	*heap_ctx = chunk_hdr_val;

	return freed_chunks;
}

static unsigned long panthor_heap_free_unused_pages(struct panthor_heap_pool *pool,
						    struct panthor_heap *heap,
						    unsigned long heap_id)
{
	u32 freed_chunks = 0;
	unsigned long freed_pages;

	freed_chunks = free_chunks_in_free_list(pool, heap, heap_id);
	freed_pages = freed_chunks * PFN_UP(heap->chunk_size);

	if (freed_chunks)
		schedule_work(&pool->heap_purge_work);

	return freed_pages;
}

unsigned long panthor_heap_pool_get_unused_pages(struct panthor_heap_pool *pool)
{
	struct panthor_heap *heap;
	unsigned long i;
	unsigned long size = 0;

	down_read(&pool->lock);
	xa_for_each_marked(&pool->xa, i, heap, HEAP_REGISTERED) {
		mutex_lock(&heap->lock);
		if (heap->chunk_count)
			size += (heap->chunk_count - 1) * heap->chunk_size;
		mutex_unlock(&heap->lock);
	}
	up_read(&pool->lock);

	return size >>= PAGE_SHIFT;
}

unsigned long panthor_heap_pool_free_unused_pages(struct panthor_heap_pool *pool)
{
	struct panthor_heap *heap;
	unsigned long i;
	unsigned long freed_pages = 0;

	down_read(&pool->lock);
	xa_for_each_marked(&pool->xa, i, heap, HEAP_REGISTERED)
		freed_pages += panthor_heap_free_unused_pages(pool, heap, i);
	up_read(&pool->lock);

	return freed_pages;
}

static void panthor_heap_pool_purge_init(struct panthor_heap_pool *pool)
{
	INIT_WORK(&pool->heap_purge_work, free_purged_chunks_work);
	mutex_init(&pool->heap_purge_lock);
	INIT_LIST_HEAD(&pool->heap_purge_list);
}

static void panthor_free_heap_chunk(struct panthor_heap_pool *pool,
				    struct panthor_heap *heap,
				    struct panthor_heap_chunk *chunk)
{
	trace_panthor_tiler_heap_free_chunk(pool->ptdev, pool->vm, heap->id, chunk->bo);

	mutex_lock(&heap->lock);
	list_del(&chunk->node);
	heap->chunk_count--;
	mutex_unlock(&heap->lock);

	if (pool->ptdev->heap_purge_enabled) {
		scoped_guard(mutex, &pool->heap_purge_lock)
			list_add(&chunk->node, &pool->heap_purge_list);
	} else {
		atomic_sub(heap->chunk_size, &pool->size);
		panthor_kernel_bo_destroy(chunk->bo);
		kfree(chunk);
	}
}

static int panthor_alloc_heap_chunk(struct panthor_heap_pool *pool,
				    struct panthor_vm *vm,
				    struct panthor_heap *heap,
				    bool initial_chunk,
				    struct panthor_heap_chunk **new_chunk_p)
{
	struct panthor_heap_chunk *chunk;
	struct panthor_heap_chunk_header *hdr;
	int ret;
	u32 kbo_flags = 0;

	chunk = kmalloc(sizeof(*chunk), GFP_KERNEL);
	if (!chunk)
		return -ENOMEM;


	chunk->bo = panthor_kernel_bo_create(
		pool->ptdev, vm, heap->chunk_size, DRM_PANTHOR_BO_NO_MMAP,
		kbo_flags, DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
		PANTHOR_VM_KERNEL_AUTO_VA, "tiler_heap_chunk");
	if (IS_ERR(chunk->bo)) {
		ret = PTR_ERR(chunk->bo);
		goto err_free_chunk;
	}


	ret = panthor_kernel_bo_vmap(chunk->bo);
	if (ret)
		goto err_destroy_bo;

	hdr = chunk->bo->kmap;
	memset(hdr, 0, sizeof(*hdr));

	chunk->purged = false;

	if (initial_chunk && !list_empty(&heap->chunks)) {
		struct panthor_heap_chunk *prev_chunk;
		u64 prev_gpuva;

		prev_chunk = list_first_entry(&heap->chunks,
					      struct panthor_heap_chunk,
					      node);

		prev_gpuva = panthor_kernel_bo_gpuva(prev_chunk->bo);
		hdr->next = (prev_gpuva & GENMASK_ULL(63, 12)) |
			    (heap->chunk_size >> 12);
	}

	if (!pool->ptdev->heap_purge_enabled)
		panthor_kernel_bo_vunmap(chunk->bo);

	trace_panthor_tiler_heap_chunk_alloc(pool->ptdev, vm, heap->id, chunk->bo);

	if (initial_chunk) {
		mutex_lock(&heap->lock);
		list_add(&chunk->node, &heap->chunks);
		heap->chunk_count++;
		mutex_unlock(&heap->lock);
	}
	if (new_chunk_p)
		*new_chunk_p = chunk;

	atomic_add(heap->chunk_size, &pool->size);

	return 0;

err_destroy_bo:
	panthor_kernel_bo_destroy(chunk->bo);

err_free_chunk:
	kfree(chunk);

	return ret;
}

static void panthor_free_heap_chunks(struct panthor_heap_pool *pool,
				     struct panthor_heap *heap)
{
	struct panthor_heap_chunk *chunk, *tmp;

	list_for_each_entry_safe(chunk, tmp, &heap->chunks, node)
		panthor_free_heap_chunk(pool, heap, chunk);
}

static int panthor_alloc_heap_chunks(struct panthor_heap_pool *pool,
				     struct panthor_vm *vm,
				     struct panthor_heap *heap,
				     u32 chunk_count)
{
	int ret;
	u32 i;

	for (i = 0; i < chunk_count; i++) {
		ret = panthor_alloc_heap_chunk(pool, vm, heap, true, NULL);
		if (ret)
			return ret;
	}

	return 0;
}

static int
panthor_heap_destroy_locked(struct panthor_heap_pool *pool, u32 handle)
{
	struct panthor_heap *heap;

	heap = xa_erase(&pool->xa, handle);
	if (!heap)
		return -EINVAL;

	ida_free(&panthor_heap_ida, heap->id);

	panthor_free_heap_chunks(pool, heap);
	mutex_destroy(&heap->lock);
	kfree(heap);
	return 0;
}

/**
 * panthor_heap_destroy() - Destroy a heap context
 * @pool: Pool this context belongs to.
 * @handle: Handle returned by panthor_heap_create().
 *
 * Return: 0 on success, error on failure.
 */
int panthor_heap_destroy(struct panthor_heap_pool *pool, unsigned long handle)
{
	struct panthor_heap *heap;
	int ret;

	down_write(&pool->lock);
	heap = xa_find(&pool->xa, &handle, handle, HEAP_REGISTERED);
	if (heap) {
		trace_panthor_tiler_heap_destroy(pool->ptdev, pool->vm, heap->id);
		ret = panthor_heap_destroy_locked(pool, handle);
	} else {
		ret = -EINVAL;
	}
	up_write(&pool->lock);

	free_purged_chunks(pool);
	return ret;
}

/**
 * panthor_heap_create() - Create a heap context
 * @pool: Pool to instantiate the heap context from.
 * @initial_chunk_count: Number of chunk allocated at initialization time.
 * Must be at least 1.
 * @chunk_size: The size of each chunk. Must be page-aligned and lie in the
 * [128k:8M] range.
 * @max_chunks: Maximum number of chunks that can be allocated.
 * @target_in_flight: Maximum number of in-flight render passes.
 * @heap_ctx_gpu_va: Pointer holding the GPU address of the allocated heap
 * context.
 * @first_chunk_gpu_va: Pointer holding the GPU address of the first chunk
 * assigned to the heap context.
 *
 * Return: a positive handle on success, a negative error otherwise.
 */
int panthor_heap_create(struct panthor_heap_pool *pool,
			u32 initial_chunk_count,
			u32 chunk_size,
			u32 max_chunks,
			u32 target_in_flight,
			u64 *heap_ctx_gpu_va,
			u64 *first_chunk_gpu_va)
{
	struct panthor_heap *heap;
	struct panthor_heap_chunk *first_chunk;
	struct panthor_vm *vm;
	int ret = 0;
	u32 id;

	if (initial_chunk_count == 0)
		return -EINVAL;

	if (initial_chunk_count > max_chunks)
		return -EINVAL;

	if (!IS_ALIGNED(chunk_size, PAGE_SIZE) ||
	    chunk_size < SZ_128K || chunk_size > SZ_8M)
		return -EINVAL;

	down_read(&pool->lock);
	vm = panthor_vm_get(pool->vm);
	up_read(&pool->lock);

	/* The pool has been destroyed, we can't create a new heap. */
	if (!vm)
		return -EINVAL;

	heap = kzalloc(sizeof(*heap), GFP_KERNEL);
	if (!heap) {
		ret = -ENOMEM;
		goto err_put_vm;
	}

	mutex_init(&heap->lock);
	INIT_LIST_HEAD(&heap->chunks);
	heap->chunk_size = chunk_size;
	heap->max_chunks = max_chunks;
	heap->target_in_flight = target_in_flight;

	ret = ida_alloc(&panthor_heap_ida, GFP_KERNEL);
	if (ret < 0)
		goto err_free_heap;

	heap->id = ret;

	trace_panthor_tiler_heap_create(pool->ptdev, vm, heap->id,
					initial_chunk_count, chunk_size);

	ret = panthor_alloc_heap_chunks(pool, vm, heap, initial_chunk_count);
	if (ret)
		goto err_free_heap_id;

	first_chunk = list_first_entry(&heap->chunks,
				       struct panthor_heap_chunk,
				       node);
	*first_chunk_gpu_va = panthor_kernel_bo_gpuva(first_chunk->bo);

	ret = xa_alloc(&pool->xa, &id, heap,
		       XA_LIMIT(0, MAX_HEAPS_PER_POOL - 1), GFP_KERNEL);
	down_write(&pool->lock);
	if (!ret) {
		/* The pool has been destroyed, we can't create a new heap. */
		if (!pool->vm) {
			xa_erase(&pool->xa, id);
			ret = -EINVAL;
		} else {
			void *gpu_ctx = panthor_get_heap_ctx(pool, id);

			memset(gpu_ctx, 0, panthor_heap_ctx_stride(pool->ptdev));
			*heap_ctx_gpu_va = panthor_kernel_bo_gpuva(pool->gpu_contexts) +
						panthor_get_heap_ctx_offset(pool, id);
			xa_set_mark(&pool->xa, id, HEAP_REGISTERED);
		}
	}
	up_write(&pool->lock);

	if (ret)
		goto err_free_heap_id;

	panthor_vm_put(vm);
	return id;

err_free_heap_id:
	ida_free(&panthor_heap_ida, heap->id);

err_free_heap:
	panthor_free_heap_chunks(pool, heap);
	free_purged_chunks(pool);
	mutex_destroy(&heap->lock);
	kfree(heap);

err_put_vm:
	panthor_vm_put(vm);
	return ret;
}

/**
 * panthor_heap_return_chunk() - Return an unused heap chunk
 * @pool: The pool this heap belongs to.
 * @heap_gpu_va: The GPU address of the heap context.
 * @chunk_gpu_va: The chunk VA to return.
 *
 * This function is used when a chunk allocated with panthor_heap_grow()
 * couldn't be linked to the heap context through the FW interface because
 * the group requesting the allocation was scheduled out in the meantime.
 *
 * Return: 0 on success, error on failure.
 */
int panthor_heap_return_chunk(struct panthor_heap_pool *pool,
			      u64 heap_gpu_va,
			      u64 chunk_gpu_va)
{
	u64 offset = heap_gpu_va - panthor_kernel_bo_gpuva(pool->gpu_contexts);
	unsigned long heap_id = (unsigned long)offset / panthor_heap_ctx_stride(pool->ptdev);
	struct panthor_heap_chunk *chunk, *tmp, *removed = NULL;
	struct panthor_heap *heap;
	int ret;

	if (offset > U32_MAX || heap_id >= MAX_HEAPS_PER_POOL)
		return -EINVAL;

	down_read(&pool->lock);

	heap = xa_find(&pool->xa, &heap_id, heap_id, HEAP_REGISTERED);
	if (!heap) {
		ret = -EINVAL;
		goto out_unlock;
	}

	chunk_gpu_va &= GENMASK_ULL(63, 12);

	if (pool->ptdev->heap_purge_enabled)
		ret = free_chunk(pool, heap, chunk_gpu_va, NULL);
	else {
		mutex_lock(&heap->lock);
		list_for_each_entry_safe(chunk, tmp, &heap->chunks, node) {
			if (panthor_kernel_bo_gpuva(chunk->bo) == chunk_gpu_va) {
				removed = chunk;
				list_del(&chunk->node);
				heap->chunk_count--;
				atomic_sub(heap->chunk_size, &pool->size);
				break;
			}
		}
		mutex_unlock(&heap->lock);

		if (removed) {
			panthor_kernel_bo_destroy(removed->bo);
			kfree(removed);
			ret = 0;
		} else {
			ret = -EINVAL;
		}
	}

out_unlock:
	up_read(&pool->lock);
	return ret;
}

/**
 * panthor_heap_grow() - Make a heap context grow.
 * @pool: The pool this heap belongs to.
 * @heap_gpu_va: The GPU address of the heap context.
 * @renderpasses_in_flight: Number of render passes currently in-flight.
 * @pending_frag_count: Number of fragment jobs waiting for execution/completion.
 * @new_chunk_gpu_va: Pointer used to return the chunk VA.
 *
 * Return:
 * - 0 if a new heap was allocated
 * - -ENOMEM if the tiler context reached the maximum number of chunks
 *   or if too many render passes are in-flight
 *   or if the allocation failed
 * - -EINVAL if any of the arguments passed to panthor_heap_grow() is invalid
 */
int panthor_heap_grow(struct panthor_heap_pool *pool,
		      u64 heap_gpu_va,
		      u32 renderpasses_in_flight,
		      u32 pending_frag_count,
		      u64 *new_chunk_gpu_va)
{
	u64 offset = heap_gpu_va - panthor_kernel_bo_gpuva(pool->gpu_contexts);
	unsigned long heap_id = (unsigned long)offset / panthor_heap_ctx_stride(pool->ptdev);
	struct panthor_heap_chunk *new_chunk = NULL;
	struct panthor_heap *heap;
	struct panthor_vm *vm = NULL;
	int ret;

	if (offset > U32_MAX || heap_id >= MAX_HEAPS_PER_POOL)
		return -EINVAL;

	down_read(&pool->lock);

	heap = xa_find(&pool->xa, &heap_id, heap_id, HEAP_REGISTERED);
	if (!heap) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if (renderpasses_in_flight > heap->target_in_flight) {
		/* Reached target number of render passes in flight.
		 * Wait for some of them to finish.
		 */
		ret = -EBUSY;
		goto out_unlock;
	}

	if (heap->chunk_count >= heap->max_chunks) {
		/* Exceeded the target number of render passes so if fragment
		 * jobs are still in flight, it may free up chunks after
		 * completion.
		 */
		ret = (pending_frag_count > 0) ? -EBUSY : -ENOMEM;
		goto out_unlock;
	}

	vm = panthor_vm_get(pool->vm);
	if (!vm) {
		drm_err(&pool->ptdev->base, "heap pool VM is gone, cannot grow heap");
		ret = -EINVAL;
		goto out_unlock;
	}

	/* FIXME: panthor_alloc_heap_chunk() triggers a kernel BO creation,
	 * which goes through the blocking allocation path. Ultimately, we
	 * want a non-blocking allocation, so we can immediately report to the
	 * FW when the system is running out of memory. In that case, the FW
	 * can call a user-provided exception handler, which might try to free
	 * some tiler memory by issuing an intermediate fragment job. If the
	 * exception handler can't do anything, it will flag the queue as
	 * faulty so the job that triggered this tiler chunk allocation and all
	 * further jobs in this queue fail immediately instead of having to
	 * wait for the job timeout.
	 */
	if (pool->ptdev->heap_purge_enabled) {
		u32 chunk_size = heap->chunk_size;

		up_read(&pool->lock);

		ret = panthor_alloc_heap_chunk(pool, vm, heap, false, &new_chunk);
		if (ret)
			goto out_put_vm;

		down_read(&pool->lock);
		if (!pool->vm) {
			/* The pool has been destroyed, we can't grow the heap. */
			ret = -EINVAL;
			goto out_unlock;
		}

		heap = xa_find(&pool->xa, &heap_id, heap_id, HEAP_REGISTERED);
		if (!heap || (chunk_size != heap->chunk_size)) {
			/* The heap itself has been destroyed. */
			ret = -EINVAL;
			goto out_unlock;
		}

		if (renderpasses_in_flight > heap->target_in_flight ||
		    heap->chunk_count >= heap->max_chunks) {
			ret = -ENOMEM;
			goto out_unlock;
		}
	} else {
		ret = panthor_alloc_heap_chunk(pool, vm, heap, false, &new_chunk);
		if (ret)
			goto out_unlock;
	}

	mutex_lock(&heap->lock);
	list_add(&new_chunk->node, &heap->chunks);
	heap->chunk_count++;
	mutex_unlock(&heap->lock);

	trace_panthor_tiler_heap_grow(pool->ptdev, vm, heap->id,
					  heap->chunk_count, heap->chunk_size);

	*new_chunk_gpu_va = (panthor_kernel_bo_gpuva(new_chunk->bo) & GENMASK_ULL(63, 12)) |
			    (heap->chunk_size >> 12);

out_unlock:
	up_read(&pool->lock);
out_put_vm:
	panthor_vm_put(vm);
	if (ret && new_chunk) {
		panthor_kernel_bo_destroy(new_chunk->bo);
		kfree(new_chunk);
	}
	return ret;
}

static void panthor_heap_pool_release(struct kref *refcount)
{
	struct panthor_heap_pool *pool =
		container_of(refcount, struct panthor_heap_pool, refcount);

	if (pool->ptdev->heap_purge_enabled)
		mutex_destroy(&pool->heap_purge_lock);
	xa_destroy(&pool->xa);
	kfree(pool);
}

/**
 * panthor_heap_pool_put() - Release a heap pool reference
 * @pool: Pool to release the reference on. Can be NULL.
 */
void panthor_heap_pool_put(struct panthor_heap_pool *pool)
{
	if (pool)
		kref_put(&pool->refcount, panthor_heap_pool_release);
}

/**
 * panthor_heap_pool_get() - Get a heap pool reference
 * @pool: Pool to get the reference on. Can be NULL.
 *
 * Return: @pool.
 */
struct panthor_heap_pool *
panthor_heap_pool_get(struct panthor_heap_pool *pool)
{
	if (pool)
		kref_get(&pool->refcount);

	return pool;
}

/**
 * panthor_heap_pool_create() - Create a heap pool
 * @ptdev: Device.
 * @vm: The VM this heap pool will be attached to.
 *
 * Heap pools might contain up to 128 heap contexts, and are per-VM.
 *
 * Return: A valid pointer on success, a negative error code otherwise.
 */
struct panthor_heap_pool *
panthor_heap_pool_create(struct panthor_device *ptdev, struct panthor_vm *vm)
{
	size_t bosize = ALIGN(MAX_HEAPS_PER_POOL *
			      panthor_heap_ctx_stride(ptdev),
			      4096);
	struct panthor_heap_pool *pool;
	struct panthor_kernel_bo *kbo = NULL;
	int ret = 0;

	pool = kzalloc(sizeof(*pool), GFP_KERNEL);
	if (!pool)
		return ERR_PTR(-ENOMEM);

	/* We want a weak ref here: the heap pool belongs to the VM, so we're
	 * sure that, as long as the heap pool exists, the VM exists too.
	 */
	pool->vm = vm;
	pool->ptdev = ptdev;
	init_rwsem(&pool->lock);
	xa_init_flags(&pool->xa, XA_FLAGS_ALLOC);
	kref_init(&pool->refcount);
	if (pool->ptdev->heap_purge_enabled)
		panthor_heap_pool_purge_init(pool);

	kbo = panthor_kernel_bo_create(ptdev, vm, bosize,
				       DRM_PANTHOR_BO_NO_MMAP,
				       0,
				       DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
				       PANTHOR_VM_KERNEL_AUTO_VA,
				       "tiler_heap_pool");
	if (IS_ERR(kbo)) {
		ret = PTR_ERR(kbo);
		goto err_destroy_pool;
	}

	ret = panthor_kernel_bo_vmap(kbo);
	if (ret) {
		panthor_kernel_bo_destroy(kbo);
		goto err_destroy_pool;
	}
	atomic_add(kbo->obj->size, &pool->size);

	pool->gpu_contexts = kbo;
	return pool;

err_destroy_pool:
	panthor_heap_pool_destroy(pool);
	return ERR_PTR(ret);
}

/**
 * panthor_heap_pool_destroy() - Destroy a heap pool.
 * @pool: Pool to destroy.
 *
 * This function destroys all heap contexts and their resources. Thus
 * preventing any use of the heap context or the chunk attached to them
 * after that point.
 *
 * If the GPU still has access to some heap contexts, a fault should be
 * triggered, which should flag the command stream groups using these
 * context as faulty.
 *
 * The heap pool object is only released when all references to this pool
 * are released.
 */
void panthor_heap_pool_destroy(struct panthor_heap_pool *pool)
{
	struct panthor_heap *heap;
	unsigned long i;

	if (!pool)
		return;

	down_write(&pool->lock);

	xa_for_each_marked(&pool->xa, i, heap, HEAP_REGISTERED)
		drm_WARN_ON(&pool->ptdev->base, panthor_heap_destroy_locked(pool, i));

	/* Reflects the fact the pool has been destroyed. */
	pool->vm = NULL;
	up_write(&pool->lock);

	if (pool->gpu_contexts) {
		atomic_sub(pool->gpu_contexts->obj->size, &pool->size);
		panthor_kernel_bo_destroy(pool->gpu_contexts);
	}
	if (pool->ptdev->heap_purge_enabled) {
		free_purged_chunks(pool);
		cancel_work_sync(&pool->heap_purge_work);
	}
	panthor_heap_pool_put(pool);
}

/**
 * panthor_heap_pool_size() - Get a heap pool's total size
 * @pool: Pool whose total chunks size to return
 *
 * Returns the aggregated size of all chunks for all heaps in the pool
 *
 */
size_t panthor_heap_pool_size(struct panthor_heap_pool *pool)
{
	if (!pool)
		return 0;

	return atomic_read(&pool->size);
}
