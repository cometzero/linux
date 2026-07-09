/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org> */
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_GEM_H__
#define __PANTHOR_GEM_H__

#include <drm/drm_gem.h>
#include <drm/drm_mm.h>

#include <linux/iosys-map.h>
#include <linux/rwsem.h>

struct panthor_device;
struct panthor_vm;

#define PANTHOR_BO_LABEL_MAXLEN	4096
#define PANTHOR_BO_CACHE_SHARE_FLAGS \
	(DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED | \
	 DRM_PANTHOR_VM_BIND_OP_MAP_COHERENT)

enum panthor_debugfs_gem_state_flags {
	PANTHOR_DEBUGFS_GEM_STATE_IMPORTED_BIT = 0,
	PANTHOR_DEBUGFS_GEM_STATE_EXPORTED_BIT = 1,

	/** @PANTHOR_DEBUGFS_GEM_STATE_FLAG_IMPORTED: GEM BO is PRIME imported. */
	PANTHOR_DEBUGFS_GEM_STATE_FLAG_IMPORTED = BIT(PANTHOR_DEBUGFS_GEM_STATE_IMPORTED_BIT),

	/** @PANTHOR_DEBUGFS_GEM_STATE_FLAG_EXPORTED: GEM BO is PRIME exported. */
	PANTHOR_DEBUGFS_GEM_STATE_FLAG_EXPORTED = BIT(PANTHOR_DEBUGFS_GEM_STATE_EXPORTED_BIT),
};

enum panthor_debugfs_gem_usage_flags {
	PANTHOR_DEBUGFS_GEM_USAGE_KERNEL_BIT = 0,
	PANTHOR_DEBUGFS_GEM_USAGE_FW_MAPPED_BIT = 1,

	/** @PANTHOR_DEBUGFS_GEM_USAGE_FLAG_KERNEL: BO is for kernel use only. */
	PANTHOR_DEBUGFS_GEM_USAGE_FLAG_KERNEL = BIT(PANTHOR_DEBUGFS_GEM_USAGE_KERNEL_BIT),

	/** @PANTHOR_DEBUGFS_GEM_USAGE_FLAG_FW_MAPPED: BO is mapped on the FW VM. */
	PANTHOR_DEBUGFS_GEM_USAGE_FLAG_FW_MAPPED = BIT(PANTHOR_DEBUGFS_GEM_USAGE_FW_MAPPED_BIT),
};

/**
 * struct panthor_gem_debugfs - GEM object's DebugFS list information
 */
struct panthor_gem_debugfs {
	/**
	 * @node: Node used to insert the object in the device-wide list of
	 * GEM objects, to display information about it through a DebugFS file.
	 */
	struct list_head node;

	/** @creator: Information about the UM process which created the GEM. */
	struct {
		/** @creator.process_name: Group leader name in owning thread's process */
		char process_name[TASK_COMM_LEN];

		/** @creator.tgid: PID of the thread's group leader within its process */
		pid_t tgid;
	} creator;

	/** @flags: Combination of panthor_debugfs_gem_usage_flags flags */
	u32 flags;
};

/**
 * enum drm_panthor_kbo_flags -  Kernel buffer object flags, passed at creation time
 */
enum drm_panthor_kbo_flags {
	/**
	 * @DRM_PANTHOR_KBO_PROTECTED_HEAP: The buffer object will be allocated
	 * from a DMA-Buf protected heap.
	 */
	DRM_PANTHOR_KBO_PROTECTED_HEAP = (1 << 0),
	/**
	 * @DRM_PANTHOR_KBO_SKIP_GPU_MAP: Skip mapping buffer object to GPU VM.
	 */
	DRM_PANTHOR_KBO_SKIP_GPU_MAP = (1 << 1),
};

/**
 * struct panthor_gem_backing - GEM memory backing related data
 */
struct panthor_gem_backing {
	/** @pages: Pages requested with drm_gem_get_pages() */
	struct page **pages;

	/** @pin_count: Number of active pin requests on this GEM */
	refcount_t pin_count;

	/** @allocated_pages: The number of allocated pages. */
	size_t allocated_pages;
};

/**
 * struct panthor_gem_cpu_map - GEM CPU mapping related data
 */
struct panthor_gem_cpu_map {
	/** @vaddr: Address returned by vmap() */
	void *vaddr;

	/** @vaddr_use_count: Number of active vmap() requests on this GEM */
	refcount_t vaddr_use_count;

	/** @mmap_count: Number of active mmap() requests on this GEM */
	refcount_t mmap_count;
};

/**
 * struct panthor_gem_dev_map - GEM device mapping related data
 */
struct panthor_gem_dev_map {
	/** @sgt: Device mapped sg_table for this GEM */
	struct sg_table *sgt;
};

/**
 * enum panthor_gem_reclaim_state - Reclaim state of a GEM object
 *
 * This is defined in descending reclaimability order and some part
 * of the code depends on that.
 */
enum panthor_gem_reclaim_state {
	/**
	 * @PANTHOR_GEM_UNUSED: GEM is currently unused
	 *
	 * This can happen when the GEM was previously vmap-ed, mmap-ed,
	 * and/or GPU mapped and got unmapped. Because pages are lazily
	 * returned to the shmem layer, we want to keep a list of such
	 * BOs, because they should be fairly easy to reclaim (no need
	 * to wait for GPU to be done, and no need to tear down user
	 * mappings either).
	 */
	PANTHOR_GEM_UNUSED,

	/**
	 * @PANTHOR_GEM_MMAPPED: GEM is currently mmap-ed
	 *
	 * When a GEM has pages allocated and the mmap_count is > 0, the
	 * GEM is placed in the mmapped list. This comes right after
	 * unused because we can relatively easily tear down user mappings.
	 */
	PANTHOR_GEM_MMAPPED,

	/**
	 * @PANTHOR_GEM_GPU_MAPPED_SINGLE_VM: GEM is GPU mapped to only one VM
	 *
	 * When a GEM is mapped to a single VM, reclaim requests have more
	 * chances to succeed, because we only need to synchronize against
	 * a single GPU context. This is more annoying than reclaiming
	 * mmap-ed pages still, because we have to wait for in-flight jobs
	 * to land, and we might not be able to acquire all necessary locks
	 * at reclaim time either.
	 */
	PANTHOR_GEM_GPU_MAPPED_SINGLE_VM,

	/**
	 * @PANTHOR_GEM_GPU_MAPPED_MULTI_VM: GEM is GPU mapped to multiple VMs
	 *
	 * Like PANTHOR_GEM_GPU_MAPPED_SINGLE_VM, but the synchronization across
	 * VMs makes such BOs harder to reclaim.
	 */
	PANTHOR_GEM_GPU_MAPPED_MULTI_VM,

	/**
	 * @PANTHOR_GEM_UNRECLAIMABLE: GEM can't be reclaimed
	 *
	 * Happens when the GEM memory is pinned. It's also the state all GEM
	 * objects start in, because no memory is allocated until explicitly
	 * requested by a CPU or GPU map, meaning there's nothing to reclaim
	 * until such an allocation happens.
	 */
	PANTHOR_GEM_UNRECLAIMABLE,
};

/**
 * struct panthor_gem_object - Driver specific GEM object.
 */
struct panthor_gem_object {
	/** @base: Inherit from drm_gem_object. */
	struct drm_gem_object base;

	/** @backing: Memory backing state */
	struct panthor_gem_backing backing;

	/** @cmap: CPU mapping state */
	struct panthor_gem_cpu_map cmap;

	/** @dmap: Device mapping state */
	struct panthor_gem_dev_map dmap;

	/** @reclaim_state: Cached reclaim state */
	enum panthor_gem_reclaim_state reclaim_state;

	/**
	 * @exclusive_vm: Exclusive VM this GEM object is attached to.
	 *
	 * If @exclusive_vm != NULL, any attempt to bind the GEM to a
	 * different VM will fail.
	 *
	 * All FW memory objects have this field set to the MCU VM.
	 */
	struct panthor_vm *exclusive_vm;

	/** @flags: Combination of drm_panthor_bo_flags flags. */
	u32 flags;

	/**
	 * @label: BO tagging fields. The label can be assigned within the
	 * driver itself or through a specific IOCTL.
	 */
	struct {
		/**
		 * @label.str: Pointer to NULL-terminated string,
		 */
		const char *str;

		/** @lock.str: Protects access to the @label.str field. */
		struct mutex lock;
	} label;

	/** @sync_priv: Private data for FW sync memory */
	void *sync_priv;

	/** @alloc_on_fault: Data required for alloc-on-fault buffers */
	struct {
		/** @alloc_on_fault.sgts: List of @sg_table, one for each chunk. */
		struct sg_table *sgts;

		/**
		 * @alloc_on_fault.granularity: Bytes to allocate and map when a fault occurs.
		 *
		 * Must of a power of two and a multiple of page size (or zero,
		 * for non-alloc-on-fault objects).
		 */
		u32 granularity;
	} alloc_on_fault;

	/**
	 * @purgeable: Flag to record if the backing for GEM object can be discarded/purged
	 *
	 * Shall be set only for the scratch buffers that are private to a VM.
	 */
	bool purgeable;

	/** @id: Integer to uniquely identify each BO for tracing purposes */
	unsigned int id;

#ifdef CONFIG_DEBUG_FS
	/** @debugfs: DebugFS list information for the GEM object */
	struct panthor_gem_debugfs debugfs;
#endif

	/** @policy_bits: Group policy bits to be used for the GEM object */
	u64 policy_bits;

	/**
	 * @cache_share_flags: Cacheability/shareability flags, stored on the
	 * first VM_BIND map request for this BO.
	 *
	 * Only @PANTHOR_BO_CACHE_SHARE_FLAGS bits are stored here.
	 */
	u64 cache_share_flags;

	/**
	 * @map_wc: map object write-combined (instead of using defaults).
	 */
	bool map_wc : 1;

	/** @protected_memory: Object was allocated from protected memory heap. */
	bool protected_memory : 1;
};

struct panthor_sync_obj_bo {
	/** @ptdev: Device. */
	struct panthor_device *ptdev;

	/**
	 * @obj: The GEM object backing this kernel buffer object.
	 */
	struct drm_gem_object *obj;

	/**
	 * @vm: VM this private buffer is attached to.
	 */
	struct panthor_vm *vm;

	/** @flags: Combination of drm_panthor_kbo_flags flags. */
	u32 flags;

	struct list_head node;

	struct drm_mm_node offset_node;
};

/**
 * struct panthor_kernel_bo - Kernel buffer object.
 *
 * These objects are only manipulated by the kernel driver and not
 * directly exposed to the userspace. The GPU address of a kernel
 * BO might be passed to userspace though.
 */
struct panthor_kernel_bo {
	/** @ptdev: Device. */
	struct panthor_device *ptdev;

	/**
	 * @obj: The GEM object backing this kernel buffer object.
	 */
	struct drm_gem_object *obj;

	/**
	 * @va_node: VA space allocated to this GEM.
	 */
	struct drm_mm_node *va_node;

	/**
	 * @kmap: Kernel CPU mapping of @gem.
	 */
	void *kmap;

	/** @flags: Combination of drm_panthor_kbo_flags flags. */
	u32 flags;
};

#define to_panthor_bo(obj) container_of_const(obj, struct panthor_gem_object, base)

struct drm_gem_object *
panthor_gem_prime_import_sg_table(struct drm_device *dev,
				  struct dma_buf_attachment *attach,
				  struct sg_table *sgt);

int
panthor_gem_create_with_handle(struct drm_file *file,
			       struct drm_device *ddev,
			       struct panthor_vm *exclusive_vm,
			       u64 *size, u32 flags, uint32_t *handle,
			       u64 *sync_offset,
			       u32 alloc_on_fault_granularity);

struct sg_table *
panthor_gem_get_dev_sgt(struct panthor_gem_object *bo);
int panthor_gem_pin(struct panthor_gem_object *bo);
void panthor_gem_unpin(struct panthor_gem_object *bo);
void panthor_gem_backing_cleanup_locked(struct panthor_gem_object *bo);
void panthor_gem_dev_map_cleanup_locked(struct panthor_gem_object *bo);
void panthor_gem_backing_pages_allocated(struct panthor_gem_object *bo, size_t allocated);
void panthor_gem_backing_pages_freed(struct panthor_gem_object *bo, size_t freed);
int panthor_gem_swapin_locked(struct panthor_gem_object *bo);
void panthor_gem_update_reclaim_state_locked(struct panthor_gem_object *bo,
					     enum panthor_gem_reclaim_state *old_state);
bool panthor_gem_try_evict(struct drm_gem_object *obj,
			   struct ww_acquire_ctx *ticket);
int panthor_gem_shrinker_init(struct panthor_device *ptdev);
void panthor_gem_shrinker_unplug(struct panthor_device *ptdev);

void panthor_gem_bo_set_label(struct drm_gem_object *obj, const char *label);
void panthor_gem_kernel_bo_set_label(struct panthor_kernel_bo *bo, const char *label);
int panthor_gem_sync(struct drm_gem_object *obj,
		     u32 type, u64 offset, u64 size);

struct drm_gem_object *
panthor_gem_prime_import(struct drm_device *dev,
			 struct dma_buf *dma_buf);

static inline u64
panthor_kernel_bo_gpuva(struct panthor_kernel_bo *bo)
{
	return bo->va_node->start;
}

static inline u64
panthor_kernel_bo_sync_offset(struct panthor_kernel_bo *bo)
{
	struct panthor_sync_obj_bo *sync_bo = to_panthor_bo(bo->obj)->sync_priv;

	return sync_bo->offset_node.start;
}

static inline size_t
panthor_kernel_bo_size(struct panthor_kernel_bo *bo)
{
	return bo->obj->size;
}

static inline int
panthor_kernel_bo_vmap(struct panthor_kernel_bo *bo)
{
	struct iosys_map map;
	int ret;

	if (bo->kmap)
		return 0;

	ret = drm_gem_vmap(bo->obj, &map);
	if (ret)
		return ret;

	bo->kmap = map.vaddr;
	return 0;
}

static inline void
panthor_kernel_bo_vunmap(struct panthor_kernel_bo *bo)
{
	if (bo->kmap) {
		struct iosys_map map = IOSYS_MAP_INIT_VADDR(bo->kmap);

		drm_gem_vunmap(bo->obj, &map);
		bo->kmap = NULL;
	}
}

static inline void
panthor_kernel_bo_vunmap_locked(struct panthor_kernel_bo *bo)
{
	dma_resv_assert_held(bo->obj->resv);

	if (bo->kmap) {
		struct iosys_map map = IOSYS_MAP_INIT_VADDR(bo->kmap);

		if (bo->obj->funcs->vunmap)
			bo->obj->funcs->vunmap(bo->obj, &map);

		bo->kmap = NULL;
	}
}

struct panthor_kernel_bo *
panthor_kernel_bo_create(struct panthor_device *ptdev, struct panthor_vm *vm,
			 size_t size, u32 bo_flags, u32 kbo_flags, u64 vm_map_flags,
			 u64 gpu_va, const char *trace_label);

void panthor_kernel_bo_destroy(struct panthor_kernel_bo *bo);

void panthor_gem_sync_sg(struct panthor_device *ptdev, struct sg_table *sgt,
			 size_t size, unsigned long offset, unsigned int type);

#ifdef CONFIG_DEBUG_FS
void panthor_gem_debugfs_init(struct drm_minor *minor);
#endif

#endif /* __PANTHOR_GEM_H__ */
