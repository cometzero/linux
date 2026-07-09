/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */

#ifndef __PANTHOR_CSF_SCHED_H__
#define __PANTHOR_CSF_SCHED_H__

#include <linux/types.h>

struct drm_panthor_group_create;
struct panthor_device;
struct panthor_file;
struct panthor_group;
struct panthor_kernel_bo;
struct panthor_scheduler;
struct panthor_vm;
struct work_struct;

void panthor_csf_group_tiler_oom_work(struct work_struct *work);
void panthor_csf_scheduler_tick(struct panthor_scheduler *sched);
void panthor_csf_sync_upd_work(struct work_struct *work);
void panthor_csf_gpu_idle_worker(struct work_struct *work);

void panthor_csf_sched_set_cs_slot_counts(struct panthor_scheduler *sched);
void panthor_csf_sched_set_csif_info(struct panthor_device *ptdev,
	struct panthor_scheduler *sched);
int panthor_csf_sched_csg_mm_init(struct panthor_device *ptdev,
	struct panthor_scheduler *sched);
struct panthor_kernel_bo *
panthor_csf_sched_alloc_suspend_buf_mem(struct panthor_device *ptdev);
struct panthor_kernel_bo *
panthor_csf_sched_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev);
void panthor_csf_sched_set_user_mmap_offsets(
	struct panthor_group *group,
	struct drm_panthor_group_create *group_args,
	u32 gid);
struct panthor_kernel_bo *
panthor_csf_sched_alloc_csg_user_io_mem(struct panthor_device *ptdev);
bool panthor_csf_sched_reset_in_progress(struct panthor_scheduler *sched,
	struct panthor_group *group);

void panthor_csf_sched_process_global_irq_locked(struct panthor_device *ptdev);
void panthor_csf_sched_process_csg_events(struct panthor_device *ptdev, u32 events);
void panthor_csf_sched_term_pending_csgs(struct panthor_device *ptdev,
	struct panthor_scheduler *sched);
int panthor_csf_sched_suspend(struct panthor_device *ptdev);
void panthor_csf_sched_resume(struct panthor_device *ptdev);

void panthor_csf_sched_kick(struct panthor_file *pfile, u32 group_handle, u32 queue_mask);

bool panthor_csf_sched_check_csg_suspend_and_handle_cs_fault(struct panthor_device *ptdev,
						u32 csg_suspend_id_bm);

int panthor_csf_sched_handle_user_io_pages_mapping(struct panthor_file *pfile,
					       struct vm_area_struct *vma);
vm_fault_t panthor_csf_sched_handle_glb_user_output_fault(struct panthor_file *pfile,
					       struct vm_fault *vmf);
unsigned long panthor_csf_sched_get_glb_user_output_mmap_offset(struct panthor_file *pfile);
bool panthor_csf_sched_is_vm_groups_empty(struct list_head *vm_groups_list);
bool panthor_csf_sched_disconnect_empty_vm_groups(struct list_head *vm_groups_list,
					      u64 min_empty_time);

void *panthor_csf_group_alloc_priv_data(void);
void panthor_csf_group_schedule_locked(struct panthor_group *group, u32 queue_mask);
bool panthor_csf_group_can_start_stop(struct panthor_group *group);
void panthor_csf_group_cleanup(struct panthor_scheduler *sched,
	struct panthor_group *group);
bool panthor_csf_group_is_idle(struct panthor_group *group);

int panthor_csf_sched_progress_timeout_kcycles_store(struct panthor_device *ptdev, u32 value);
void panthor_csf_sched_unplug(struct panthor_device *ptdev);
void panthor_csf_sched_prepare_for_vm_destruction(struct panthor_device *ptdev);
int panthor_csf_sched_set_pwroff_timer_us(struct panthor_device *ptdev, u64 value_us);
void panthor_csf_sched_handle_protm_fault(struct panthor_device *ptdev);
void panthor_csf_sched_term_active_ctx_grps(struct panthor_device *ptdev);
void panthor_csf_sched_mark_grps_in_vm_timedout(struct panthor_vm *vm);
#endif
