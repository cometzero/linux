/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

/* Unstable/experimental events. SHOULD NOT BE UPSTREAMED UNTIL WE STABILISE. */

#undef TRACE_SYSTEM
#define TRACE_SYSTEM panthor_unstable

#if !defined(_PANTHOR_TRACE_DEFS_H) || defined(TRACE_HEADER_MULTI_READ)
#define _PANTHOR_TRACE_DEFS_H

#include <linux/tracepoint.h>
#include <linux/device.h>

#include <drm/drm_file.h>

#include "panthor_aw.h"
#include "panthor_device.h"
#include "panthor_gem.h"
#include "panthor_mmu.h"
#include "panthor_sched_common.h"
#include "panthor_xgs.h"

DECLARE_EVENT_CLASS(panthor_device_generic_event_class,
	TP_PROTO(struct panthor_device *ptdev),
	TP_ARGS(ptdev),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
	),
	TP_fast_assign(
		__assign_str(devname);
	),
	TP_printk("dev=%s", __get_str(devname))
);

/**
 * DOC: Memory tracepoints
 * =======================
 *
 * NOTE: Traces are unstable currently.
 *
 * The memory tracepoints are disambiguated by the ``(dev, client_id, vm_id)``
 * triplet. The user may find the client ID of the current process by looking at
 * the ``fdinfo`` of the open render node, via ``/proc/<pid>/fdinfo/<fd>``.
 *
 * The VM 0 is a special case: it is globally unique and not associated with a
 * client ID, only a device. This is because this corresponds to the MCU address
 * space, which is unique per device.
 *
 * The following set of traces is used to track operations related to Buffer
 * Object (BO), on userspace or kernelspace request:
 */

TRACE_EVENT(panthor_vm_create,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm),
	TP_ARGS(ptdev, vm),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d", __get_str(dev), __entry->client_id,
		__entry->vm_id)
);

TRACE_EVENT(panthor_vm_destroy,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm),
	TP_ARGS(ptdev, vm),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d", __get_str(dev), __entry->client_id,
		__entry->vm_id)
);

DECLARE_EVENT_CLASS(panthor_tiler_heap_event_class,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm, unsigned int heap_id,
		 u32 chunk_count, u32 chunk_size),
	TP_ARGS(ptdev, vm, heap_id, chunk_count, chunk_size),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
		__field(u32, heap_id)
		__field(u32, chunk_count)
		__field(u32, chunk_size)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
		__entry->heap_id = heap_id;
		__entry->chunk_count = chunk_count;
		__entry->chunk_size = chunk_size;
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d, heap_id=%u, chunk_count=%u, chunk_size=0x%x",
		  __get_str(dev), __entry->client_id, __entry->vm_id, __entry->heap_id,
		  __entry->chunk_count, __entry->chunk_size)
);

/**
 * DOC: panthor_tiler_heap_create - A tiler heap instance is being created.
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: The VM ID the BO is bound to.
 * - ``heap_id``: The unique heap identifier.
 * - ``chunk_count``: The amount of chunks allocated by the heap.
 * - ``chunk_size``: The size of each heap chunk.
 */
DEFINE_EVENT(panthor_tiler_heap_event_class,
	     panthor_tiler_heap_create,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm, unsigned int heap_id,
		      u32 chunk_count, u32 chunk_size),
	     TP_ARGS(ptdev, vm, heap_id, chunk_count, chunk_size));

/**
 * DOC: panthor_tiler_heap_grow - Tiler heap is being grown.
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: The VM ID the BO is bound to.
 * - ``heap_id``: The unique heap identifier.
 * - ``chunk_count``: The amount of chunks allocated by the heap.
 * - ``chunk_size``: The size of each heap chunk.
 */
DEFINE_EVENT(panthor_tiler_heap_event_class,
	     panthor_tiler_heap_grow,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm, unsigned int heap_id,
		      u32 chunk_count, u32 chunk_size),
	     TP_ARGS(ptdev, vm, heap_id, chunk_count, chunk_size));

/**
 * DOC: panthor_tiler_heap_destroy - Tiler heap is destroyed.
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: The VM ID the BO is bound to.
 * - ``heap_id``: The unique heap identifier.
 */
TRACE_EVENT(panthor_tiler_heap_destroy,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm, unsigned int heap_id),
	TP_ARGS(ptdev, vm, heap_id),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
		__field(u32, heap_id)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
		__entry->heap_id = heap_id;
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d, heap_id=%u", __get_str(dev),
		__entry->client_id, __entry->vm_id, __entry->heap_id)
);

DECLARE_EVENT_CLASS(panthor_tiler_heap_chunk_event_class,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm, unsigned int heap_id,
		 struct panthor_kernel_bo *bo),
	TP_ARGS(ptdev, vm, heap_id, bo),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(u64, chunk_va)
		__field(s32, vm_id)
		__field(u32, heap_id)
		__field(u32, bo_id)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
		__entry->heap_id = heap_id;
		__entry->bo_id = to_panthor_bo(bo->obj)->id;
		__entry->chunk_va = panthor_kernel_bo_gpuva(bo);
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d, heap_id=%u, bo_id=%u, chunk_va=0x%llx",
		  __get_str(dev), __entry->client_id, __entry->vm_id, __entry->heap_id,
		  __entry->bo_id, __entry->chunk_va)
);

/**
 * DOC: panthor_tiler_heap_chunk_alloc - Tiler heap chunk allocated.
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: The VM ID the BO is bound to.
 * - ``heap_id``: The unique heap identifier.
 * - ``bo_id``: BO identifier.
 * - ``chunk_va``: GPU VA of chunk.
 */
DEFINE_EVENT(panthor_tiler_heap_chunk_event_class,
	     panthor_tiler_heap_chunk_alloc,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm, unsigned int heap_id,
		      struct panthor_kernel_bo *bo),
	     TP_ARGS(ptdev, vm, heap_id, bo));

/**
 * DOC: panthor_tiler_heap_free_chunk - Tiler heap chunk freed.
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: The VM ID the BO is bound to.
 * - ``heap_id``: The unique heap identifier.
 * - ``bo_id``: BO identifier.
 * - ``chunk_va``: GPU VA of chunk.
 */
DEFINE_EVENT(panthor_tiler_heap_chunk_event_class,
	     panthor_tiler_heap_free_chunk,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm, unsigned int heap_id,
		      struct panthor_kernel_bo *bo),
	     TP_ARGS(ptdev, vm, heap_id, bo));

/**
 * DOC: panthor_mem_bo_create - User-requested buffer object creation.
 * - ``dev``: Unique device identifier.
 * - ``bo_id``: BO identifier.
 * - ``size``: BO size, in bytes.
 */
TRACE_EVENT(panthor_mem_bo_create,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_gem_object *bo, size_t size),
	TP_ARGS(ptdev, bo, size),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u32, bo_id)
		__field(size_t, size)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->bo_id = bo->id;
		__entry->size = size;
	),
	TP_printk("dev=%s, bo_id=%u, size=0x%zx",
		  __get_str(dev), __entry->bo_id, __entry->size)
);

/**
 * DOC: panthor_mem_bo_destroy - The destruction of a GEM backing.
 * - ``dev``: Unique device identifier.
 * - ``bo_id``: address to BO, used for identification purposes.
 */
TRACE_EVENT(panthor_mem_bo_destroy,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_gem_object *bo),
	TP_ARGS(ptdev, bo),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u32, bo_id)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->bo_id = bo->id;
	),
	TP_printk("dev=%s, bo_id=%u", __get_str(dev), __entry->bo_id)
);


/**
 * DOC: panthor_mem_bo_evict - The buffer object has been evicted from the VM.
 * - ``dev``: Unique device identifier.
 * - ``bo_id``: BO identifier.
 * - ``allocated_pages``: Number of pages allocated by this buffer object.
 */
TRACE_EVENT(panthor_mem_bo_evict,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_gem_object *bo),
	TP_ARGS(ptdev, bo),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u32, bo_id)
		__field(size_t, allocated_pages)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->bo_id = bo->id;
		__entry->allocated_pages = bo->backing.allocated_pages;
	),
	TP_printk("dev=%s, bo_id=%u, allocated_pages=%zd",
		  __get_str(dev), __entry->bo_id, __entry->allocated_pages)
);

/**
 * DOC: panthor_mem_bo_bind - User/kernel-requested buffer object mapping to GPU
 *                            Virtual Address.
 *
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: VM to which the BO is attached.
 * - ``bo_id``: BO identifier.
 * - ``gpu_va``: GPU Virtual Address the BO is mapped to.
 * - ``range``: BO mapping range to GPU VA.
 */
TRACE_EVENT(panthor_mem_bo_bind,
	TP_PROTO(struct panthor_device *ptdev, u64 client_id, struct panthor_vm *vm,
		 struct panthor_gem_object *bo, u64 gpu_va, u64 range),
	TP_ARGS(ptdev, client_id, vm, bo, gpu_va, range),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
		__field(u32, bo_id)
		__field(u64, gpu_va)
		__field(u64, range)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = client_id,
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
		__entry->bo_id = bo->id;
		__entry->gpu_va = gpu_va;
		__entry->range = range;
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d, bo_id=%u, gpu_va=0x%llx, range=0x%llx",
		__get_str(dev), __entry->client_id, __entry->vm_id, __entry->bo_id, __entry->gpu_va,
		__entry->range)
);

/**
 * DOC: panthor_mem_bo_unbind - User/kernel-requested buffer object unmapping
 *                              from GPU Virtual Address.
 *
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: VM to which the BO is attached.
 * - ``bo_id``: BO identifier.
 * - ``gpu_va``: GPU Virtual Address the BO is mapped to.
 * - ``range``: BO mapping range to GPU VA.
 */
TRACE_EVENT(panthor_mem_bo_unbind,
	TP_PROTO(struct panthor_device *ptdev, u64 client_id, struct panthor_vm *vm,
		 struct panthor_gem_object *bo, u64 gpu_va, u64 range),
	TP_ARGS(ptdev, client_id, vm, bo, gpu_va, range),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
		__field(u32, bo_id)
		__field(u64, gpu_va)
		__field(u64, range)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = client_id;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
		__entry->bo_id = bo->id;
		__entry->gpu_va = gpu_va;
		__entry->range = range;
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d, bo_id=%u, gpu_va=0x%llx, range=0x%llx",
		__get_str(dev), __entry->client_id, __entry->vm_id, __entry->bo_id, __entry->gpu_va,
		__entry->range)
);

/**
 * DOC: panthor_mem_kbo_bound - Kernel-requested buffer object, created and bound
 *                              to GPU Virtual Address. These are always associated
 *                              with VM 0 and are kernel-created, so they do not
 *                              have a client ID associated to them.
 *
 * - ``dev``: Unique device identifier.
 * - ``bo_id``: BO identifier.
 * - ``type``: Unique BO label:
 *     - ``fw_io``: FW IO interface memory.
 *     - ``fw_csg_iface``: FW CSG interface memory.
 *     - ``fw_csg_set_iface``: FW CSG set interface memory.
 *     - ``fw_ptr``: FW data buffer pointers.
 *     - ``fw_section_load``: FW binary section load.
 *     - ``fw_section_patch``: FW binary section patch.
 *     - ``perf_sampler``: Performance counter sampler.
 *     - ``profiling_slots``: Job profiling data slots.
 *     - ``protm_suspend_buf``: Protection mode suspend buffer for a command
 *                              stream group.
 *     - ``ring_buf``: Command stream queue ring-buffer.
 *     - ``suspend_buf``: Suspend buffer for a command stream group.
 *     - ``syncobjs``: Queue synchronization objects.
 *     - ``tiler_heap_chunk``: Tiler heap chunk.
 *     - ``tiler_heap_pool``: Tiler heap pool.
 *     - ``trace_buf``: Command stream queue trace ring-buffer.
 *     - ``trace_index_buf``: Command stream group trace index buffer.
 * - ``size``: BO size, in bytes.
 * - ``bo_flags``: Combination of @enum drm_panthor_bo_flags flags.
 * - ``kbo_flags``: Combination of @enum drm_panthor_kbo_flags flags.
 * - ``vm_map_flags``: Combination of @enum drm_panthor_vm_bind_op_flags (only
 *                     those that are related to map operations).
 */
TRACE_EVENT(panthor_mem_kbo_bound,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_kernel_bo *kbo, const char *type,
		 u32 bo_flags, u32 kbo_flags, u32 vm_map_flags),
	TP_ARGS(ptdev, kbo, type, bo_flags, kbo_flags, vm_map_flags),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u32, bo_id)
		__string(type, type)
		__field(size_t, size)
		__field(u32, bo_flags)
		__field(u32, kbo_flags)
		__field(u32, vm_map_flags)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->bo_id = to_panthor_bo(kbo->obj)->id;
		__assign_str(type);
		__entry->size = panthor_kernel_bo_size(kbo);
		__entry->bo_flags = bo_flags;
		__entry->kbo_flags = kbo_flags;
		__entry->vm_map_flags = vm_map_flags;
	),
	TP_printk("dev=%s, bo_id=%u, type=%s, size=0x%zx, bo_flags=0x%x, kbo_flags=0x%x, vm_map_flags=0x%x",
		__get_str(dev), __entry->bo_id, __get_str(type), __entry->size, __entry->bo_flags,
		__entry->kbo_flags, __entry->vm_map_flags)
);

/**
 * DOC: panthor_mem_kbo_destroy - The destruction of a kernel requested
 *                                buffer object.
 *
 * - ``dev``: Unique device identifier.
 * - ``bo_id``: BO identifier.
 */
TRACE_EVENT(panthor_mem_kbo_destroy,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_kernel_bo *kbo),
	TP_ARGS(ptdev, kbo),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u32, bo_id)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->bo_id = to_panthor_bo(kbo->obj)->id;
	),
	TP_printk("dev=%s, bo_id=%u", __get_str(dev), __entry->bo_id)
);

/**
 * DOC: panthor_mem_shrinker_count - The shrinker count operation executed.
 * - ``dev``: Unique device identifier.
 * - ``count``: The number of evictable buffer objects
 */
TRACE_EVENT(panthor_mem_shrinker_count,
	TP_PROTO(struct panthor_device *ptdev, unsigned long count),
	TP_ARGS(ptdev, count),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(unsigned long, count)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->count = count;
	),
	TP_printk("dev=%s, count=%lu", __get_str(dev), __entry->count)
);

/**
 * DOC: panthor_mem_shrinker_scan - The shrinker scan operation executed.
 * - ``dev``: Unique device identifier.
 * - ``freed``: The number of freed buffer objects.
 * - ``remaining``: The number of buffer objects that were requested to
 *                  scan that were not freed.
 */
TRACE_EVENT(panthor_mem_shrinker_scan,
	TP_PROTO(struct panthor_device *ptdev, unsigned long freed, unsigned long remaining),
	TP_ARGS(ptdev, freed, remaining),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(unsigned long, freed)
		__field(unsigned long, remaining)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->freed = freed;
		__entry->remaining = remaining;
	),
	TP_printk("dev=%s, freed=%lu, remaining=%lu",
		  __get_str(dev), __entry->freed, __entry->remaining)
);

/**
 * DOC: panthor_mem_protm_requested - The FW has requested the device
 *                                    enter a protected memory region.
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_mem_protm_requested,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_mem_protm_entered - The device has entered a protected
 *                                  memory region.
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_mem_protm_entered,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_mem_protm_enter_failed - The device has failed to enter
 *                                       a protected memory region.
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_mem_protm_enter_failed,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_mem_protm_exited - The device has exited a protected memory region.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_mem_protm_exited,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

DECLARE_EVENT_CLASS(panthor_device_fw_vm_event_class,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm),
	TP_ARGS(ptdev, vm),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d",
		  __get_str(dev), __entry->client_id, __entry->vm_id)
);

/**
 * DOC: panthor_device_fw_alloc_protm_suspend_buf - A protected memory suspend buffer for a
 *                                                  command stream group has been allocated.
 *
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: VM to which the BO is attached.
 */
DEFINE_EVENT(panthor_device_fw_vm_event_class,
	     panthor_device_fw_alloc_protm_suspend_buf,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm),
	     TP_ARGS(ptdev, vm));

/**
 * DOC: panthor_device_fw_alloc_suspend_buf - A suspend buffer for a command stream
 *                                            group has been allocated.
 *
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: VM to which the BO is attached.
 */
DEFINE_EVENT(panthor_device_fw_vm_event_class,
	     panthor_device_fw_alloc_suspend_buf,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm),
	     TP_ARGS(ptdev, vm));

/**
 * DOC: panthor_device_vm_alloc_on_fault - The buffer object has allocated its
 *                                         backing due to a page fault.
 *
 * - ``dev``: Unique device identifier.
 * - ``client_id``: Unique identifier of the user process.
 * - ``vm_id``: VM to which the BO is attached.
 * - ``bo_id``: BO identifier.
 * - ``size``: BO size, in bytes.
 */
TRACE_EVENT(panthor_device_vm_alloc_on_fault,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		 struct panthor_gem_object *bo, u32 size),
	TP_ARGS(ptdev, vm, bo, size),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
		__field(u32, bo_id)
		__field(u32, size)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
		__entry->bo_id = bo->id;
		__entry->size = size;
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d, bo_id=%u, size=%u",
		__get_str(dev), __entry->client_id, __entry->vm_id,
		__entry->bo_id, __entry->size)

);

TRACE_EVENT(panthor_group_state,
	TP_PROTO(
		struct panthor_device *ptdev,
		const char *fn,
		struct panthor_file *pfile,
		u32 handle,
		s32 csg_id,
		const char *state
	),
	TP_ARGS(ptdev, fn, pfile, handle, csg_id, state),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__string(fn, fn)
		__field(u64, client_id)
		__field(u32, handle)
		__field(s32, csg_id)
		__string(state, state)
	),
	TP_fast_assign(
		__assign_str(dev);
		__assign_str(fn);
		__entry->client_id = pfile->drm_file->client_id;
		__entry->handle = handle;
		__entry->csg_id = csg_id;
		__assign_str(state);
	),
	TP_printk(
		"dev=%s, fn=%s, client_id=%llu, handle=%u, csg_id=%d, state=%s",
		__get_str(dev),
		__get_str(fn),
		__entry->client_id,
		__entry->handle,
		__entry->csg_id,
		__get_str(state)
	)
);

TRACE_EVENT(panthor_fw_toggle_reqs,
	TP_PROTO(
		const char *fn,
		const char *in_reg,
		const char *out_reg,
		u32 req,
		u32 ack,
		u32 val
	),
	TP_ARGS(fn, in_reg, out_reg, req, ack, val),
	TP_STRUCT__entry(
		__string(fn, fn)
		__string(in_reg, in_reg)
		__string(out_reg, out_reg)
		__field(u32, req)
		__field(u32, ack)
		__field(u32, val)
	),
	TP_fast_assign(
		__assign_str(fn);
		__assign_str(in_reg);
		__assign_str(out_reg);
		__entry->req = req;
		__entry->ack = ack;
		__entry->val = val;
	),
	TP_printk(
		"fn=%s, %s=0x%x -> 0x%x, %s=0x%x",
		__get_str(fn),
		__get_str(in_reg),
		__entry->req,
		__entry->val,
		__get_str(out_reg),
		__entry->ack
	)
);

TRACE_EVENT(panthor_fw_toggle_reqs64,
	TP_PROTO(
		const char *fn,
		const char *in_reg,
		const char *out_reg,
		u64 req,
		u64 ack,
		u64 val
	),
	TP_ARGS(fn, in_reg, out_reg, req, ack, val),
	TP_STRUCT__entry(
		__string(fn, fn)
		__string(in_reg, in_reg)
		__string(out_reg, out_reg)
		__field(u64, req)
		__field(u64, ack)
		__field(u64, val)
	),
	TP_fast_assign(
		__assign_str(fn);
		__assign_str(in_reg);
		__assign_str(out_reg);
		__entry->req = req;
		__entry->ack = ack;
		__entry->val = val;
	),
	TP_printk(
		"fn=%s, %s=0x%llx -> 0x%llx, %s=0x%llx",
		__get_str(fn),
		__get_str(in_reg),
		__entry->req,
		__entry->val,
		__get_str(out_reg),
		__entry->ack
	)
);

TRACE_EVENT(panthor_fw_update_reqs,
	TP_PROTO(
		const char *fn,
		const char *in_reg,
		u32 req,
		u32 val
	),
	TP_ARGS(fn, in_reg, req, val),
	TP_STRUCT__entry(
		__string(fn, fn)
		__string(in_reg, in_reg)
		__field(u32, req)
		__field(u32, val)
	),
	TP_fast_assign(
		__assign_str(fn);
		__assign_str(in_reg);
		__entry->req = req;
		__entry->val = val;
	),
	TP_printk(
		"fn=%s, %s=0x%x -> 0x%x",
		__get_str(fn),
		__get_str(in_reg),
		__entry->req,
		__entry->val
	)
);

TRACE_EVENT(panthor_fw_update_reqs64,
	TP_PROTO(
		const char *fn,
		const char *in_reg,
		u64 req,
		u64 val
	),
	TP_ARGS(fn, in_reg, req, val),
	TP_STRUCT__entry(
		__string(fn, fn)
		__string(in_reg, in_reg)
		__field(u64, req)
		__field(u64, val)
	),
	TP_fast_assign(
		__assign_str(fn);
		__assign_str(in_reg);
		__entry->req = req;
		__entry->val = val;
	),
	TP_printk(
		"fn=%s, %s=0x%llx -> 0x%llx",
		__get_str(fn),
		__get_str(in_reg),
		__entry->req,
		__entry->val
	)
);

TRACE_EVENT(panthor_sched_wait_csg_term_ack,
	TP_PROTO(
		struct panthor_device *ptdev,
		s32 csg_id
	),
	TP_ARGS(ptdev, csg_id),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(s32, csg_id)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->csg_id = csg_id;
	),
	TP_printk(
		"dev=%s, csg_id=%d",
		__get_str(dev),
		__entry->csg_id
	)
);

TRACE_EVENT(panthor_sched_csg_pending_req,
	TP_PROTO(
		struct panthor_device *ptdev,
		s32 csg_id,
		u32 req,
		u32 ack
	),
	TP_ARGS(ptdev, csg_id, req, ack),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(s32, csg_id)
		__field(u32, req)
		__field(u32, ack)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->csg_id = csg_id;
		__entry->req = req;
		__entry->ack = ack;
	),
	TP_printk(
		"dev=%s, csg_id=%d, req=0x%x, ack=0x%x",
		__get_str(dev),
		__entry->csg_id,
		__entry->req,
		__entry->ack
	)
);

TRACE_DEFINE_ENUM(PANTHOR_AW_STATE_INIT);
TRACE_DEFINE_ENUM(PANTHOR_AW_STATE_READY);
TRACE_DEFINE_ENUM(PANTHOR_AW_STATE_GPU_REQUEST);
TRACE_DEFINE_ENUM(PANTHOR_AW_STATE_GPU_GRANTED);
TRACE_DEFINE_ENUM(PANTHOR_AW_STATE_GPU_STOP);
TRACE_DEFINE_ENUM(PANTHOR_AW_STATE_GPU_STOPPED);

#define show_aw_state(state)						\
	__print_symbolic(state,						\
		{ PANTHOR_AW_STATE_INIT,	"INIT" },		\
		{ PANTHOR_AW_STATE_READY,	"READY" },		\
		{ PANTHOR_AW_STATE_GPU_REQUEST,	"GPU_REQUEST" },	\
		{ PANTHOR_AW_STATE_GPU_GRANTED,	"GPU_GRANTED" },	\
		{ PANTHOR_AW_STATE_GPU_STOP,	"GPU_STOP" },		\
		{ PANTHOR_AW_STATE_GPU_STOPPED,	"GPU_STOPPED" })

TRACE_EVENT(panthor_aw_set_state,
	TP_PROTO(
		struct panthor_device *ptdev,
		enum aw_states old_state,
		enum aw_states new_state
	),
	TP_ARGS(ptdev, old_state, new_state),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(int, old_state)
		__field(int, new_state)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->old_state = old_state;
		__entry->new_state = new_state;
	),
	TP_printk(
		"dev=%s, old=%s, new=%s",
		__get_str(dev),
		show_aw_state(__entry->old_state),
		show_aw_state(__entry->new_state)
	)
);

TRACE_EVENT(panthor_aw_msg_tx,
	TP_PROTO(
		struct panthor_device *ptdev,
		const char *dir,
		u64 message,
		const char *msg_string
	),
	TP_ARGS(ptdev, dir, message, msg_string),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__string(dir, dir)
		__string(msg_string, msg_string)
		__field(u64, message)
	),
	TP_fast_assign(
		__assign_str(dev);
		__assign_str(dir);
		__assign_str(msg_string);
		__entry->message = message;
	),
	TP_printk(
		"dev=%s, dir=%s, message=0x%llx (%s)",
		__get_str(dev),
		__get_str(dir),
		__entry->message,
		__get_str(msg_string)
	)
);
#define trace_panthor_aw_msg_send(_ptdev, _msg, _msg_str) \
	trace_panthor_aw_msg_tx(_ptdev, "SEND", _msg, _msg_str)
#define trace_panthor_aw_msg_recv(_ptdev, _msg, _msg_str) \
	trace_panthor_aw_msg_tx(_ptdev, "RECV", _msg, _msg_str)

DECLARE_EVENT_CLASS(panthor_vm_xgs_queue_event_class,
	TP_PROTO(
		struct panthor_device *ptdev,
		struct panthor_vm *vm,
		struct panthor_xgs_queue *queue
	),
	TP_ARGS(ptdev, vm, queue),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(u64, queue_id)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->queue_id  = panthor_xgs_queue_id(queue);
	),
	TP_printk(
		"dev=%s, client_id=%llu, queue_id=%llu",
		__get_str(devname),
		__entry->client_id,
		__entry->queue_id
	)
);

DEFINE_EVENT(panthor_vm_xgs_queue_event_class,
	     panthor_vm_xgs_queue_create,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue),
	     TP_ARGS(ptdev, vm, queue));
DEFINE_EVENT(panthor_vm_xgs_queue_event_class,
	     panthor_vm_xgs_queue_release_work,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue),
	     TP_ARGS(ptdev, vm, queue));
DEFINE_EVENT(panthor_vm_xgs_queue_event_class,
	     panthor_vm_xgs_queue_destroy,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue),
	     TP_ARGS(ptdev, vm, queue));


DECLARE_EVENT_CLASS(panthor_vm_xgs_job_event_class,
	TP_PROTO(
		struct panthor_device *ptdev,
		struct panthor_vm *vm,
		struct panthor_xgs_queue *queue,
		struct drm_sched_job *job
	),
	TP_ARGS(ptdev, vm, queue, job),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(u64, queue_id)
		__field(u32, job_id)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->queue_id = panthor_xgs_queue_id(queue);
		__entry->job_id = panthor_xgs_job_id(job);
	),
	TP_printk(
		"dev=%s, client_id=%llu, queue_id=%llu, job_id=%u",
		__get_str(devname),
		__entry->client_id,
		__entry->queue_id,
		__entry->job_id
	)
);

DEFINE_EVENT(panthor_vm_xgs_job_event_class,
	     panthor_vm_xgs_job_create,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue, struct drm_sched_job *job),
	     TP_ARGS(ptdev, vm, queue, job));
DEFINE_EVENT(panthor_vm_xgs_job_event_class,
	     panthor_vm_xgs_job_run,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue, struct drm_sched_job *job),
	     TP_ARGS(ptdev, vm, queue, job));
DEFINE_EVENT(panthor_vm_xgs_job_event_class,
	     panthor_vm_xgs_job_try_run,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue, struct drm_sched_job *job),
	     TP_ARGS(ptdev, vm, queue, job));
DEFINE_EVENT(panthor_vm_xgs_job_event_class,
	     panthor_vm_xgs_job_timedout,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue, struct drm_sched_job *job),
	     TP_ARGS(ptdev, vm, queue, job));

TRACE_EVENT(panthor_vm_xgs_job_completed,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		 struct panthor_xgs_queue *queue, struct drm_sched_job *job,
		 int completion_status),
	TP_ARGS(ptdev, vm, queue, job, completion_status),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(u64, queue_id)
		__field(u32, job_id)
		__field(int, completion_status)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->queue_id = panthor_xgs_queue_id(queue);
		__entry->job_id = panthor_xgs_job_id(job);
		__entry->completion_status = completion_status;
	),
	TP_printk(
		"dev=%s, client_id=%llu, queue_id=%llu, job_id=%u, completion_status=%pe",
		__get_str(devname),
		__entry->client_id,
		__entry->queue_id,
		__entry->job_id,
		ERR_PTR(__entry->completion_status)
	)
);

TRACE_DEFINE_ENUM(DRM_PANTHOR_XGS_OP_WAIT_LE);
TRACE_DEFINE_ENUM(DRM_PANTHOR_XGS_OP_WAIT_GT);
TRACE_DEFINE_ENUM(DRM_PANTHOR_XGS_OP_SIGNAL_SET);
TRACE_DEFINE_ENUM(DRM_PANTHOR_XGS_OP_SIGNAL_ADD);

DECLARE_EVENT_CLASS(panthor_vm_xgs_job_op_event_class,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		 struct panthor_xgs_queue *queue, struct drm_sched_job *job,
		 struct drm_panthor_xgs_op *op),
	TP_ARGS(ptdev, vm, queue, job, op),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(u64, queue_id)
		__field(u32, job_id)
		__field(u64, cqs_addr)
		__field(int, op_type)
		__field(u64, op_value)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->queue_id = panthor_xgs_queue_id(queue);
		__entry->job_id = panthor_xgs_job_id(job);
		__entry->cqs_addr = op->addr;
		__entry->op_type = op->op;
		__entry->op_value = op->value;
	),
	TP_printk(
		"dev=%s, client_id=%llu, queue_id=%llu, job_id=%u, cqs_addr=0x%llx, op_type=%s, op_value=%llu",
		__get_str(devname),
		__entry->client_id,
		__entry->queue_id,
		__entry->job_id,
		__entry->cqs_addr,
		__print_symbolic(__entry->op_type,
				 {DRM_PANTHOR_XGS_OP_WAIT_LE,    "Wait LE"},
				 {DRM_PANTHOR_XGS_OP_WAIT_GT,    "Wait GT"},
				 {DRM_PANTHOR_XGS_OP_SIGNAL_SET, "Signal Set"},
				 {DRM_PANTHOR_XGS_OP_SIGNAL_ADD, "Signal Add"}
				),
		__entry->op_value
	)
);

DEFINE_EVENT(panthor_vm_xgs_job_op_event_class,
	     panthor_vm_xgs_job_op_wait,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue, struct drm_sched_job *job,
		      struct drm_panthor_xgs_op *op),
	     TP_ARGS(ptdev, vm, queue, job, op));
DEFINE_EVENT(panthor_vm_xgs_job_op_event_class,
	     panthor_vm_xgs_job_op_signal,
	     TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		      struct panthor_xgs_queue *queue, struct drm_sched_job *job,
		      struct drm_panthor_xgs_op *op),
	     TP_ARGS(ptdev, vm, queue, job, op));

TRACE_EVENT(panthor_vm_xgs_job_run_deferred,
	TP_PROTO(
		struct panthor_device *ptdev,
		struct panthor_vm *vm,
		struct panthor_xgs_queue *queue,
		struct drm_sched_job *job,
		s64 seqno
	),
	TP_ARGS(ptdev, vm, queue, job, seqno),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(u64, queue_id)
		__field(u32, job_id)
		__field(s64, seqno)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->queue_id = panthor_xgs_queue_id(queue);
		__entry->job_id = panthor_xgs_job_id(job);
		__entry->seqno = seqno;
	),
	TP_printk(
		"dev=%s, client_id=%llu, queue_id=%llu, job_id=%u, seqno=%lld",
		__get_str(devname),
		__entry->client_id,
		__entry->queue_id,
		__entry->job_id,
		__entry->seqno
	)
);

TRACE_EVENT(panthor_vm_xgs_job_deps_error,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		 struct panthor_xgs_queue *queue, struct drm_sched_job *job,
		 struct dma_fence *fence, int error_code),
	TP_ARGS(ptdev, vm, queue, job, fence, error_code),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(u64, queue_id)
		__field(u32, job_id)
		__field(u64, dma_fence_context)
		__field(u64, dma_fence_seqno)
		__field(int, error_code)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->queue_id = panthor_xgs_queue_id(queue);
		__entry->job_id = panthor_xgs_job_id(job);
		__entry->dma_fence_context = fence->context;
		__entry->dma_fence_seqno = fence->seqno;
		__entry->error_code = error_code;
	),
	TP_printk(
		"dev=%s, client_id=%llu, queue_id=%llu, job_id=%u, dep_context=%llu, dep_seqno=%llu, error_code=%pe",
		__get_str(devname),
		__entry->client_id,
		__entry->queue_id,
		__entry->job_id,
		__entry->dma_fence_context,
		__entry->dma_fence_seqno,
		ERR_PTR(__entry->error_code)
	)
);

TRACE_EVENT(panthor_vm_queue_timedout,
	TP_PROTO(
		struct panthor_device *ptdev,
		struct panthor_vm *vm,
		struct panthor_group *group,
		struct panthor_queue *queue,
		u64 curr_instr
	),
	TP_ARGS(ptdev, vm, group, queue, curr_instr),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(u32, group_id)
		__field(u64, queue_id)
		__field(u64, curr_instr)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->group_id = group->handle;
		__entry->queue_id = queue->fence_ctx.id;
		__entry->curr_instr = curr_instr;
	),
	TP_printk(
		"dev=%s, client_id=%llu, group_id=%u, queue_id=%llu, curr_instr=0x%llx",
		__get_str(devname),
		__entry->client_id,
		__entry->group_id,
		__entry->queue_id,
		__entry->curr_instr
	)
);

DECLARE_EVENT_CLASS(panthor_client,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_file *pfile),
	TP_ARGS(ptdev, pfile),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = pfile->drm_file->client_id;
		),
	TP_printk("dev=%s, client_id=%llu", __get_str(dev), __entry->client_id)
);

/**
 * DOC: Panthor client tracepoints
 * ================================
 *
 * NOTE: Traces are currently unstable.
 *
 * These tracepoints indicate when a panthor client (equivalent to
 * a drm_file) is created, and destroyed along. This is used to
 * correlate events submitted against a single open file node via
 * the client ID.
 */
DEFINE_EVENT(panthor_client, panthor_client_create,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_file *pfile),
	TP_ARGS(ptdev, pfile)
);

DEFINE_EVENT(panthor_client, panthor_client_destroy,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_file *pfile),
	TP_ARGS(ptdev, pfile)
);

/**
 * DOC: Host-FW Power Management tracepoints
 * =========================================
 *
 * NOTE: Traces are unstable currently.
 *
 * These tracepoints relate to device wide events and therefore only the device
 * name ``dev`` can be used to identify this tracepoint, along with any event
 * specific data.
 *
 * The following set of traces is used to track events relating to
 * host <-> firmware power management.
 *
 * The listed tracepoints can be used to measure time spent by the FW on power
 * operations.
 */

/**
 * DOC: panthor_device_fw_start_failed - The firmware startup has failed.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_fw_start_failed,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_fw_enabled - The firmware has been successfully been enabled.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_fw_enabled,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_fw_stop_failed - The firmware has failed to stop.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_fw_stop_failed,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_fw_disabled - The firmware has successfully been disabled.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_fw_disabled,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_fw_start - The firmware has been reequested to boot.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_fw_start,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_fw_stop - The firmware has been requested to disable.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_fw_stop,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: Power Management tracepoints
 * =================================
 *
 * NOTE: Traces are unstable currently.
 *
 * These tracepoints relate to device wide events and therefore only the device
 * name ``dev`` can be used to identify this tracepoint, along with any event
 * specific data.
 *
 * The following set of traces is used to track events used by the system and
 * runtime suspend and resume functionality.
 *
 * The purpose of these tracepoints is to track and measure the time spent
 * completing power operations especially under a virtualized load.
 *
 * For timing purposes it may be useful to measure the length of certain events
 * generally via the formula:
 * - ``timestamp(tracepoint_end) - timestamp(tracepoint_begin)``.
 */

/** DOC: PM Specific Generic Events */

/**
 * DOC: panthor_device_power_always_on_enabled - Always was enabled.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_power_always_on_enabled,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_power_always_on_disabled - Always was disabled.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_power_always_on_disabled,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_power_fw_boot_failed - The firmware has reported a boot failure.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_power_fw_boot_failed,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_power_system_prepare_skipped - The system prepare function
 *                                                    has skipped the suspend call.
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_power_system_prepare_skipped,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_power_gpu_suspended - The gpu subsystem has been suspended.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_power_gpu_suspended,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));

/**
 * DOC: panthor_device_power_gpu_resumed - The gpu subsystem has been resumed.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_power_gpu_resumed,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));


TRACE_DEFINE_ENUM(PANTHOR_DEVICE_PM_STATE_ACTIVE);
TRACE_DEFINE_ENUM(PANTHOR_DEVICE_PM_STATE_SUSPENDED);

DECLARE_EVENT_CLASS(panthor_device_pm_state_event_class,
	TP_PROTO(struct panthor_device *ptdev, enum panthor_device_pm_state state),
	TP_ARGS(ptdev, state),
	TP_STRUCT__entry(
		__string(devname, dev_name(ptdev->base.dev))
		__field(enum panthor_device_pm_state, state)
	),
	TP_fast_assign(
		__assign_str(devname);
		__entry->state = state;
	),
	TP_printk("dev=%s, state=%s",
		  __get_str(devname),
		  __print_symbolic(__entry->state,
				   {PANTHOR_DEVICE_PM_STATE_ACTIVE,    "Active"},
				   {PANTHOR_DEVICE_PM_STATE_SUSPENDED, "Suspended"}
				  ))
);

/** DOC: panthor_device_power_state - PM state has been set to a new value.
 * - ``dev``: Unique device identifier.
 * - ``state``: The state that has just been changed to:
 *     - ``PANTHOR_DEVICE_PM_STATE_SUSPENDED`` - Suspended low power state.
 *     - ``PANTHOR_DEVICE_PM_STATE_ACTIVE`` - Active state, driver operates as normal.
 */
DEFINE_EVENT(panthor_device_pm_state_event_class,
	     panthor_device_power_state,
	     TP_PROTO(struct panthor_device *ptdev, enum panthor_device_pm_state state),
	     TP_ARGS(ptdev, state));

/**
 * DOC: panthor_device_power_target - PM target state has been set to a new value.
 * - ``dev``: Unique device identifier.
 * - ``state``: The state that the target has just been changed to:
 *     - ``PANTHOR_DEVICE_PM_STATE_SUSPENDED`` - Suspended low power state.
 *     - ``PANTHOR_DEVICE_PM_STATE_ACTIVE`` - Active state, driver operates as normal.
 */
DEFINE_EVENT(panthor_device_pm_state_event_class,
	     panthor_device_power_target,
	     TP_PROTO(struct panthor_device *ptdev, enum panthor_device_pm_state state),
	     TP_ARGS(ptdev, state));

#ifndef DEFINE_DEVICE_GENERIC_GUARD
#define DEFINE_DEVICE_GENERIC_GUARD(event_guard_name)			\
	DEFINE_EVENT(panthor_device_generic_event_class,		\
		     event_guard_name##_begin,				\
		     TP_PROTO(struct panthor_device *ptdev),		\
		     TP_ARGS(ptdev));					\
	DEFINE_EVENT(panthor_device_generic_event_class,		\
		     event_guard_name##_end,				\
		     TP_PROTO(struct panthor_device *ptdev),		\
		     TP_ARGS(ptdev));					\
	DEFINE_GUARD(trace_##event_guard_name, struct panthor_device *, \
		     trace_##event_guard_name##_begin(_T),		\
		     trace_##event_guard_name##_end(_T))
#else
#undef  DEFINE_DEVICE_GENERIC_GUARD
#define DEFINE_DEVICE_GENERIC_GUARD(event_guard_name)	     \
	DEFINE_EVENT(panthor_device_generic_event_class,     \
		     event_guard_name##_begin,		     \
		     TP_PROTO(struct panthor_device *ptdev), \
		     TP_ARGS(ptdev));			     \
	DEFINE_EVENT(panthor_device_generic_event_class,     \
		     event_guard_name##_end,		     \
		     TP_PROTO(struct panthor_device *ptdev), \
		     TP_ARGS(ptdev));
#endif /* DEFINE_DEVICE_GENERIC_GUARD */

/**
 * DOC: panthor_device_power_system_suspend_begin - A system suspend has begun.
 * - ``dev``: Unique device identifier.
 */
/**
 * DOC: panthor_device_power_system_suspend_end - A system suspend has ended
 *                                                (regardless of success).
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_power_system_suspend);
#undef trace_panthor_device_power_system_suspend_guard
#define trace_panthor_device_power_system_suspend_guard \
	guard(trace_panthor_device_power_system_suspend)

/**
 * DOC:panthor_device_power_runtime_suspend_begin - A runtime (GPU wide) suspend
 *                                                  has begun.
 *
 * - ``dev``: Unique device identifier.
 */
/**
 * DOC: panthor_device_power_runtime_suspend_end - A runtime (GPU wide) suspend
 *                                                 has ended (regardless of success).
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_power_runtime_suspend);
#undef trace_panthor_device_power_runtime_suspend_guard
#define trace_panthor_device_power_runtime_suspend_guard \
	guard(trace_panthor_device_power_runtime_suspend)

/**
 * DOC: panthor_device_power_runtime_idle_begin - A runtime (GPU wide) idle has begun.
 * - ``dev``: Unique device identifier.
 */
/**
 * DOC: panthor_device_power_runtime_idle_end - A runtime (GPU wide) idle has ended
 *                                              (regardless of success).
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_power_runtime_idle);
#undef trace_panthor_device_power_runtime_idle_guard
#define trace_panthor_device_power_runtime_idle_guard guard(trace_panthor_device_power_runtime_idle)

/**
 * DOC: panthor_device_power_suspend_begin - A generic Panthor suspend has begun.
 * - ``dev``: Unique device identifier.
 *
 * This includes generic suspend functionality which is used by both runtime and
 * system suspend.
 *
 * The significant components of the suspend path consist of tracepoint pairs:
 *
 * - ``panthor_device_fw_stop`` to ``panthor_device_fw_disabled``
 *   or ``panthor_device_fw_stop_failed``
 *
 * - ``panthor_device_l2_power_off_begin`` to ``panthor_device_l2_power_off_end``
 */
/**
 * DOC: panthor_device_power_suspend_end - A generic Panthor suspend has ended
 *                                         (regardless of success).
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_power_suspend);
#undef trace_panthor_device_power_suspend_guard
#define trace_panthor_device_power_suspend_guard guard(trace_panthor_device_power_suspend)

/**
 * DOC: panthor_device_power_resume_begin - A generic Panthor resume has begun.
 * - ``dev``: Unique device identifier.
 *
 * This is used for both runtime and system resume.
 * The significant components of the resume path consist of trace pairs:
 *
 * - ``panthor_device_l2_power_on_begin`` to ``panthor_device_l2_power_on_end``
 *
 * - ``panthor_device_fw_start`` to ``panthor_device_fw_enabled``
 *     or ``panthor_device_fw_start_failed``
 */
/**
 * DOC: panthor_device_power_resume_end - A generic Panthor resume has ended
 *                                        (regardless of success).
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_power_resume);
#undef trace_panthor_device_power_resume_guard
#define trace_panthor_device_power_resume_guard guard(trace_panthor_device_power_resume)

/**
 * DOC: panthor_device_l2_power_on_begin - L2 cache power on has begun.
 * - ``dev``: Unique device identifier.
 */
/**
 * DOC: panthor_device_l2_power_on_end - L2 cache power on has ended
 *                                       (regardless of success).
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_l2_power_on);
#undef trace_panthor_device_l2_power_on_guard
#define trace_panthor_device_l2_power_on_guard guard(trace_panthor_device_l2_power_on)

/**
 * DOC: panthor_device_l2_power_off_begin - L2 cache power off has begun.
 * - ``dev``: Unique device identifier.
 */
/**
 * DOC: panthor_device_l2_power_off_end - L2 cache power off has ended
 *                                        (regardless of success).
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_l2_power_off);
#undef trace_panthor_device_l2_power_off_guard
#define trace_panthor_device_l2_power_off_guard guard(trace_panthor_device_l2_power_off)

/**
 * DOC: panthor_device_power_reset_begin - A device reset has begun.
 * - ``dev``: Unique device identifier.
 */
/**
 * DOC: panthor_device_power_reset_end - A device reset has ended.
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_power_reset);
#undef trace_panthor_device_power_reset_guard
#define trace_panthor_device_power_reset_guard guard(trace_panthor_device_power_reset)

/**
 * DOC: panthor_device_power_set_core_mask - The core mask has been set to a new value.
 * - ``dev``: Unique device identifier.
 * - ``core_mask``: New core mask value.
 */
TRACE_EVENT(panthor_device_power_set_core_mask,
	TP_PROTO(struct panthor_device *ptdev, u64 core_mask),
	TP_ARGS(ptdev, core_mask),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, core_mask)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->core_mask = core_mask;
	),
	TP_printk("dev=%s, core_mask=0x%llx", __get_str(dev), __entry->core_mask)
);

/**
 * DOC: panthor_device_fw_gpu_suspend_begin - The FW receives a GPU SUSPEND request
 * - ``ptdev``: The Panthor device.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	panthor_device_fw_gpu_suspend_begin,
	TP_PROTO(struct panthor_device *ptdev),
	TP_ARGS(ptdev));

/**
 * DOC: panthor_device_fw_gpu_suspend_end - The FW finished suspending the GPU
 * - ``ptdev``: The Panthor device.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	panthor_device_fw_gpu_suspend_end,
	TP_PROTO(struct panthor_device *ptdev),
	TP_ARGS(ptdev));

/**
 * DOC: FW/GPU tracepoints
 * ====================
 *
 * NOTE: Traces are unstable currently.
 *
 * These tracepoints relate to device wide events and therefore only the device
 * name ``dev`` can be used to identify this tracepoint, along with any event
 * specific data.
 *
 * The following set of traces is used to track events relating to firmware
 * operations.
 */

/**
 * DOC: panthor_device_gpu_soft_reset_timedout  - The GPU soft reset has timedout.
 * - ``dev``: Unique device identifier.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_device_gpu_soft_reset_timedout,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));


/**
 * DOC: panthor_device_gpu_soft_reset_begin - The GPU has been issued a soft reset.
 * - ``dev``: Unique device identifier.
 */
/**
 * DOC: panthor_device_gpu_soft_reset_end - The GPU soft reset has finished
 *                                        (regardless of success).
 *
 * - ``dev``: Unique device identifier.
 */
DEFINE_DEVICE_GENERIC_GUARD(panthor_device_gpu_soft_reset);
#undef trace_panthor_device_gpu_soft_reset_guard
#define trace_panthor_device_gpu_soft_reset_guard guard(trace_panthor_device_gpu_soft_reset)

/**
 * DOC: Virtualization tracepoints (panthor AW)
 * =====================================================
 *
 * NOTE: Traces are unstable currently.
 *
 * These tracepoints cover Panthor's virtualization stack. They can be used to
 * gather timing metrics for profiling purposes.
 */

/**
 * DOC: panthor_aw_window_opened - The access window has been opened.
 * - ``dev``: Unique device identifier.
 *
 * This can be used alongside the tracepoint ``panthor_arbitration_partition_command``:
 * - ``OPEN_WINDOW`` to profile the time taken to grant the GPU.
 */
DEFINE_EVENT(panthor_device_generic_event_class,
	     panthor_aw_window_opened,
	     TP_PROTO(struct panthor_device *ptdev),
	     TP_ARGS(ptdev));



/*
 * Generic stringy events - useful for investigations and prototyping.
 * These will never be stabilised and never upstreamed.
 */
#ifndef DEFINE_PANTHOR_EVENT_FAMILY
#define DEFINE_PANTHOR_EVENT_FAMILY(__family_name, __proto, __args, \
				    __struct_entry, __fast_assign, __printk) \
	DECLARE_EVENT_CLASS(__family_name, PARAMS(__proto), PARAMS(__args), \
			    PARAMS(__struct_entry), PARAMS(__fast_assign), PARAMS(__printk)); \
	DEFINE_EVENT(__family_name, __family_name##_marker, PARAMS(__proto), PARAMS(__args)); \
	DEFINE_EVENT(__family_name, __family_name##_state, PARAMS(__proto), PARAMS(__args)); \
	DEFINE_EVENT(__family_name, __family_name##_work_begin, PARAMS(__proto), PARAMS(__args)); \
	DEFINE_EVENT(__family_name, __family_name##_work_end, PARAMS(__proto), PARAMS(__args))
#endif

DEFINE_PANTHOR_EVENT_FAMILY(panthor_device_generic,
	TP_PROTO(struct panthor_device *ptdev, const char *subsystem, const char *name),
	TP_ARGS(ptdev, subsystem, name),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__string(subsystem, subsystem)
		__string(name, name)
	),
	TP_fast_assign(
		__assign_str(dev);
		__assign_str(subsystem);
		__assign_str(name);
	),
	TP_printk("dev=%s, subsystem=%s, name=%s",
		  __get_str(dev), __get_str(subsystem), __get_str(name))
);
#ifndef trace_panthor_device_generic_work_guard
#define trace_panthor_device_generic_work_guard(__ptdev, __subsystem, __name) \
	CLASS(panthor_device_generic_guard, \
	      __UNIQUE_ID(panthor_device_generic_guard))(__ptdev, __subsystem, __name)
#endif /* trace_panthor_device_generic_work_guard */

DEFINE_PANTHOR_EVENT_FAMILY(panthor_vm_generic,
	TP_PROTO(struct panthor_device *ptdev, struct panthor_vm *vm,
		 const char *subsystem, const char *name),
	TP_ARGS(ptdev, vm, subsystem, name),
	TP_STRUCT__entry(
		__string(dev, dev_name(ptdev->base.dev))
		__field(u64, client_id)
		__field(s32, vm_id)
		__string(subsystem, subsystem)
		__string(name, name)
	),
	TP_fast_assign(
		__assign_str(dev);
		__entry->client_id = vm ? panthor_vm_client_id(vm) : 0;
		__entry->vm_id = vm ? panthor_vm_id(vm) : -1;
		__assign_str(subsystem);
		__assign_str(name);
	),
	TP_printk("dev=%s, client_id=%llu, vm_id=%d, subsystem=%s, name=%s",
		  __get_str(dev), __entry->client_id, __entry->vm_id, __get_str(subsystem),
		  __get_str(name))
);
#ifndef trace_panthor_vm_generic_work_guard
#define trace_panthor_vm_generic_work_guard(__ptdev, __vm, __subsystem, __name) \
	CLASS(panthor_vm_generic_guard, \
	      __UNIQUE_ID(panthor_vm_generic_guard))(__ptdev, __vm, __subsystem, __name)
#endif /* trace_panthor_vm_generic_work_guard */

#undef DEFINE_PANTHOR_EVENT_FAMILY

#include "panthor_fw_csffw_tl_tp.h"

#endif /* _PANTHOR_TRACE_DEFS_H */

/* In case of ddk_module, kernel base has to be overridden */
#ifndef PANTHOR_TRACE_BASE
#define PANTHOR_TRACE_BASE ../../drivers/gpu/drm/panthor
#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH PANTHOR_TRACE_BASE
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE panthor_trace_defs
#include <trace/define_trace.h>
