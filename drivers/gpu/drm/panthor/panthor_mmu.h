/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org> */
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_MMU_H__
#define __PANTHOR_MMU_H__

#include <linux/cleanup.h>
#include <linux/dma-resv.h>

#define POLICY_GROUP_DEFAULT_ID   0
#define POLICY_GROUP_DEFAULT_BITS 0ULL

struct drm_exec;
struct drm_file;
struct drm_minor;
struct drm_mm_node;
struct drm_sched_job;
struct drm_memory_stats;
struct scatterlist;

struct drm_panthor_bo_sync_op;
struct drm_panthor_vm_bind_op;
struct drm_panthor_vm_create;
struct panthor_device;
struct panthor_file;
struct panthor_gem_object;
struct panthor_heap_pool;
struct panthor_kernel_bo;
struct panthor_dev_snapshot;
struct panthor_vm;
struct panthor_vm_pool;
struct panthor_vma;
struct panthor_mmu;
struct panthor_sync_obj_bo;

/**
 * struct panthor_vm_fault - VM-level fault.
 */
struct panthor_vm_fault {
	/** @address: Virtual address of a faulting access. */
	u64 address;

	/** @status: Status register containing fault information. */
	u32 status;

	/** @valid_address: Whether the address is a valid virtual address. */
	bool valid_address;
};

/**
 * struct panthor_vm_range_snapshot
 */
struct panthor_vm_range_snapshot {
	/** @addr: Start of range. */
	u64 addr;

	/** @size: Size of range. */
	u64 size;

	/** @gem_obj: GEM object (for dumping purposes, do NOT dereference on print). */
	struct drm_gem_object *gem_obj;

	/** @gem_id: Panthor BO id. */
	u32 gem_id;

	/** @gem_flags: Panthor BO flags. */
	u32 gem_flags;

	/** @gem_offset: Offset of GEM object. */
	u64 gem_offset;

	/** @flags: Combination of drm_panthor_vm_bind_op_flags. */
	u64 flags;

	/** @data: Content of BO at @addr. */
	char *data;

	/**
	 * @data_size: Size of @data array. Can be smaller than @size if
	 * DRM_PANTHOR_VM_BIND_OP_MAP_SINGLE_PAGE was used for mapping.
	 */
	u64 data_size;
};

/**
 * struct panthor_vm_snapshot
 */
struct panthor_vm_snapshot {
	/** @vm_id: Id of VM. */
	u32 vm_id;

	/** @name: Name of VM. */
	char *name;

	/** @va_mm_start: Start of VA space. */
	u64 va_mm_start;

	/** @va_mm_size: Size of VA space. */
	u64 va_mm_size;

	/** @num_ranges: Number of ranges. */
	u32 num_ranges;

	/** @ranges: Array of @num_ranges ranges. */
	struct panthor_vm_range_snapshot *ranges;
};

/**
 * struct panthor_mmu_snapshot
 */
struct panthor_mmu_snapshot {
	/** @num_vms: Number of VMs. */
	u32 num_vms;

	/** @vms: VMs. */
	struct panthor_vm_snapshot *vms;
};

int panthor_mmu_init(struct panthor_device *ptdev);
void panthor_mmu_unplug(struct panthor_device *ptdev);
void panthor_mmu_pre_reset(struct panthor_device *ptdev);
void panthor_mmu_post_reset(struct panthor_device *ptdev);
void panthor_mmu_suspend(struct panthor_device *ptdev);
void panthor_mmu_resume(struct panthor_device *ptdev);

int panthor_vm_map_bo_range(struct panthor_vm *vm, struct panthor_gem_object *bo,
			    u64 offset, u64 size, u64 va, u64 flags);
int panthor_vm_unmap_range(struct panthor_vm *vm, u64 va, u64 size);
int panthor_vm_active_with_jasid(struct panthor_vm *vm, int jasid,
				 bool force_enable);
int panthor_vm_alloc_id(struct panthor_vm *vm);
void panthor_vm_free_id(struct panthor_vm *vm);
int panthor_vm_jasid(struct panthor_vm *vm);
unsigned long panthor_vm_reclaim_pages_count(struct panthor_device *ptdev);
unsigned long panthor_vm_reclaim_priv_bos(struct panthor_device *ptdev,
					  unsigned long nr_to_free,
					  unsigned long *remaining,
					  u64 min_empty_time);
int panthor_vm_validate(struct panthor_vm *vm);
void panthor_vm_add_group_to_list(struct panthor_vm *vm,
	struct list_head *group_node);
void panthor_vm_remove_group_from_list(struct panthor_vm *vm,
	struct list_head *group_node);
void panthor_vm_unlink_purged_kbo(struct panthor_kernel_bo *kbo);
void panthor_vm_disconnect_lock(struct panthor_vm *vm);
void panthor_vm_disconnect_unlock(struct panthor_vm *vm);
void panthor_vm_unmap_pages_direct(struct panthor_vm *vm, u64 iova, u64 size);
int panthor_vm_map_sync_bo(struct panthor_vm *vm, struct panthor_sync_obj_bo *sync_bo);
void panthor_vm_unmap_sync_bo(struct panthor_vm *vm, struct panthor_sync_obj_bo *sync_bo);
void panthor_vm_cleanup_unused_sync_buf_array_elems(struct panthor_device *ptdev);
u64 panthor_vm_get_sync_bo_gpu_va(struct panthor_vm *vm, u64 offset);
int panthor_vm_active(struct panthor_vm *vm);
void panthor_vm_idle(struct panthor_vm *vm);
int panthor_vm_as(struct panthor_vm *vm);
struct panthor_gem_object *
panthor_vm_get_bo_for_va(struct panthor_vm *vm, u64 va, u64 *bo_offset);

u32 panthor_vm_page_size(struct panthor_vm *vm);
u32 panthor_vm_l2_entry_span(struct panthor_vm *vm);
int panthor_vm_flush_all(struct panthor_vm *vm);

struct panthor_heap_pool *
panthor_vm_get_heap_pool(struct panthor_vm *vm, bool create);

void panthor_vm_heaps_sizes(struct panthor_file *pfile, struct drm_memory_stats *stats);

struct panthor_vm *panthor_vm_get(struct panthor_vm *vm);
void panthor_vm_put(struct panthor_vm *vm);
DEFINE_FREE(panthor_vm_put, struct panthor_vm*, if (_T) panthor_vm_put(_T));

struct panthor_device *panthor_vm_device(struct panthor_vm *vm);
u32 panthor_vm_id(const struct panthor_vm *vm);
u64 panthor_vm_client_id(const struct panthor_vm *vm);
struct panthor_vm *panthor_vm_create(struct panthor_device *ptdev, bool for_mcu,
				     u64 kernel_va_start, u64 kernel_va_size,
				     u64 kernel_auto_va_start,
				     u64 kernel_auto_va_size);

void panthor_vm_update_bo_reclaim_lru_locked(struct panthor_gem_object *bo);
void panthor_vm_update_bo_reclaim_lru_purgeable(struct panthor_gem_object *bo);
int panthor_vm_evict_bo_mappings_locked(struct panthor_gem_object *bo);
unsigned long
panthor_mmu_reclaim_priv_bos(struct panthor_device *ptdev,
			     unsigned int nr_to_scan, unsigned long *remaining,
			     bool (*shrink)(struct drm_gem_object *,
					    struct ww_acquire_ctx *));
int panthor_vm_prepare_mapped_bos_resvs(struct drm_exec *exec,
					struct panthor_vm *vm,
					u32 slot_count);
int panthor_vm_add_bos_resvs_deps_to_job(struct panthor_vm *vm,
					 struct drm_sched_job *job);
void panthor_vm_add_job_fence_to_bos_resvs(struct panthor_vm *vm,
					   struct drm_sched_job *job);

struct dma_resv *panthor_vm_resv(struct panthor_vm *vm);
struct drm_gem_object *panthor_vm_root_gem(struct panthor_vm *vm);

void panthor_vm_pool_destroy(struct panthor_file *pfile);
int panthor_vm_pool_create(struct panthor_file *pfile);
int panthor_vm_pool_create_vm(struct panthor_file *pfile,
			      struct drm_panthor_vm_create *args);
int panthor_vm_pool_destroy_vm(struct panthor_vm_pool *pool, u32 handle);
struct panthor_vm *panthor_vm_pool_get_vm(struct panthor_vm_pool *pool,
					  unsigned long handle);

bool panthor_vm_has_unhandled_faults(struct panthor_vm *vm);
bool panthor_vm_is_unusable(struct panthor_vm *vm);
bool panthor_vm_is_destroyed(struct panthor_vm *vm);

/*
 * PANTHOR_VM_KERNEL_AUTO_VA: Use this magic address when you want the GEM
 * logic to auto-allocate the virtual address in the reserved kernel VA range.
 */
#define PANTHOR_VM_KERNEL_AUTO_VA		~0ull

int panthor_vm_alloc_va(struct panthor_vm *vm, u64 va, u64 size,
			struct drm_mm_node *va_node);
void panthor_vm_free_va(struct panthor_vm *vm, struct drm_mm_node *va_node);

int panthor_vm_bind_exec_sync_op(struct drm_file *file,
				 struct panthor_vm *vm,
				 struct drm_panthor_vm_bind_op *op);

struct drm_sched_job *
panthor_vm_bind_job_create(struct drm_file *file,
			   struct panthor_vm *vm,
			   const struct drm_panthor_vm_bind_op *op);
void panthor_vm_bind_job_put(struct drm_sched_job *job);
int panthor_vm_bind_job_prepare_resvs(struct drm_exec *exec,
				      struct drm_sched_job *job);
void panthor_vm_bind_job_update_resvs(struct drm_exec *exec, struct drm_sched_job *job);
void panthor_vm_update_resvs(struct panthor_vm *vm, struct drm_exec *exec,
			     struct dma_fence *fence,
			     enum dma_resv_usage private_usage,
			     enum dma_resv_usage extobj_usage);

int panthor_mmu_pt_cache_init(struct panthor_device *ptdev);
void panthor_mmu_pt_cache_fini(void);

void panthor_mmu_report_gpu_fault(struct panthor_device *ptdev, u32 fault_status);

struct panthor_vm_fault *panthor_vm_get_fault(struct panthor_vm *vm);


#ifdef CONFIG_DEBUG_FS
void panthor_mmu_debugfs_init(struct drm_minor *minor);
#endif

int panthor_mmu_snapshot(struct panthor_dev_snapshot *snap);
void panthor_mmu_snapshot_print(struct drm_printer *p, struct panthor_mmu_snapshot *mmu);
void panthor_mmu_snapshot_free(struct panthor_mmu_snapshot *mmu);

int panthor_mmu_wait_mcu_as_active_int(struct panthor_device *ptdev);
struct panthor_kernel_bo *panthor_vm_ctx_priv_kbo(struct panthor_vm *vm);
struct panthor_kernel_bo *panthor_vm_ctx_input_kbo(struct panthor_vm *vm);
int panthor_vm_sync_userptr(struct panthor_file *pfile, struct drm_panthor_bo_sync_op *op);

#endif
