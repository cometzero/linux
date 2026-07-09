/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_AM_SCHED_H__
#define __PANTHOR_AM_SCHED_H__

#include <linux/types.h>

struct drm_panthor_group_create;
struct panthor_device;
struct panthor_file;
struct panthor_group;
struct panthor_kernel_bo;
struct panthor_scheduler;
struct panthor_vm;
struct work_struct;

void panthor_sched_update_groups_state_on_reset(struct panthor_device *ptdev);

void panthor_am_group_process_tiler_oom(struct panthor_group *group);
void panthor_am_scheduler_tick(struct panthor_scheduler *sched);
void panthor_am_sync_update_now(struct panthor_file *pfile);
void panthor_am_sched_sync_update_eval_blocked_groups_locked(struct panthor_file *pfile);
void panthor_am_gpu_idle_worker(struct work_struct *work);

void panthor_am_sched_set_cs_slot_counts(struct panthor_scheduler *sched);
void panthor_am_sched_set_csif_info(struct panthor_device *ptdev,
	struct panthor_scheduler *sched);
int panthor_am_sched_csg_mm_init(struct panthor_device *ptdev,
	struct panthor_scheduler *sched);
struct panthor_kernel_bo *
panthor_am_sched_alloc_suspend_buf_mem(struct panthor_device *ptdev);
struct panthor_kernel_bo *
panthor_am_sched_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev);
void panthor_am_sched_set_user_mmap_offsets(
	struct panthor_group *group,
	struct drm_panthor_group_create *group_args,
	u32 gid);
struct panthor_kernel_bo *
panthor_am_sched_alloc_csg_user_io_mem(struct panthor_device *ptdev);
struct panthor_kernel_bo *
panthor_am_sched_alloc_csg_iface_mem(struct panthor_device *ptdev);
bool panthor_am_sched_reset_in_progress(struct panthor_scheduler *sched,
	struct panthor_group *group);

void panthor_am_sched_process_global_irq_locked(struct panthor_device *ptdev);
void panthor_am_sched_process_csg_events(struct panthor_device *ptdev, u32 events);
void panthor_am_sched_term_pending_csgs(struct panthor_device *ptdev,
	struct panthor_scheduler *sched);
int panthor_am_sched_suspend(struct panthor_device *ptdev);
void panthor_am_sched_resume(struct panthor_device *ptdev);

void panthor_am_sched_kick(struct panthor_file *pfile, u32 group_handle, u32 queue_mask);

bool panthor_am_sched_check_csg_suspend_and_handle_cs_fault(struct panthor_device *ptdev,
						u32 csg_suspend_id_bm);

int panthor_am_sched_handle_user_io_pages_mapping(struct panthor_file *pfile,
					       struct vm_area_struct *vma);
vm_fault_t panthor_am_sched_handle_glb_user_output_fault(struct panthor_file *pfile,
					       struct vm_fault *vmf);
unsigned long panthor_am_sched_get_glb_user_output_mmap_offset(struct panthor_file *pfile);
bool panthor_am_sched_is_vm_groups_empty(struct list_head *vm_groups_list);
bool panthor_am_sched_disconnect_empty_vm_groups(struct list_head *vm_groups_list,
					      u64 min_empty_time);

void *panthor_am_group_alloc_priv_data(void);
void panthor_am_group_schedule_locked(struct panthor_group *group, u32 queue_mask);
bool panthor_am_group_can_start_stop(struct panthor_group *group);
void panthor_am_group_cleanup(struct panthor_scheduler *sched,
	struct panthor_group *group);
bool panthor_am_group_is_idle(struct panthor_group *group);
int panthor_am_sched_progress_timeout_kcycles_store(struct panthor_device *ptdev, u32 value);
void panthor_am_sched_send_sample_sync_blk_cnt(struct list_head *vm_groups_list);

/**
 * panthor_am_sched_handle_db_mirror_irq() - Handler for doorbell mirror interrupt.
 * @ptdev: Device.
 *
 * Doorbell mirror interrupt must be invoked only after MCU FW entered into SLEEP.
 * This function will wake up MCU FW from SLEEP.
 */
void panthor_am_sched_handle_db_mirror_irq(struct panthor_device *ptdev);

/**
 * panthor_am_sched_handle_yield_irq() - Handler for YIELD_NOW/YIELD_IDLE interrupts.
 * @ptdev: Device.
 * @status: pending IRQ status.
 *
 * This function will Wake up MCU if it's already in SLEEP.
 * It will also disable idle timer so that if idle timer value has been updated
 * it will take effect on next scheduler tick.
 */
void panthor_am_sched_handle_yield_irq(struct panthor_device *ptdev, u32 status);

void panthor_am_sched_unplug(struct panthor_device *ptdev);

unsigned long
panthor_am_sched_empty_csgs_reclaim_pages_count(struct panthor_device *ptdev);
unsigned long
panthor_am_sched_empty_csgs_reclaim_priv_bos(struct panthor_device *ptdev,
					     unsigned int nr_to_scan,
					     unsigned long *remaining);
#ifdef CONFIG_DEBUG_FS
void panthor_am_sched_debugfs_init(struct drm_minor *minor);
#endif

void panthor_am_sched_prepare_for_vm_destruction(struct panthor_device *ptdev,
						 struct list_head *vm_groups_list);

void panthor_am_sched_dump_vm_group_gpuq(struct panthor_device *ptdev, struct panthor_vm *vm);
void panthor_am_sched_signal_groups(struct panthor_device *ptdev, struct panthor_vm *vm);
int panthor_am_sched_set_pwroff_timer_us(struct panthor_device *ptdev, u64 value_us);
void panthor_am_sched_handle_protm_fault(struct panthor_device *ptdev);
void panthor_am_sched_term_active_ctx_grps(struct panthor_device *ptdev);
void panthor_am_sched_mark_grps_in_vm_timedout(struct panthor_vm *vm);
#endif
