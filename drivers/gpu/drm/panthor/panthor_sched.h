/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_SCHED_H__
#define __PANTHOR_SCHED_H__

#include <linux/mm_types.h>
#include <linux/types.h>

struct drm_exec;
struct drm_gem_object;
struct drm_sched_job;
struct drm_memory_stats;
struct drm_panthor_group_create;
struct drm_panthor_queue_create;
struct drm_panthor_group_get_state;
struct drm_panthor_queue_submit;
struct drm_panthor_queue_event;
struct panthor_device;
struct panthor_file;
struct panthor_scheduler;
struct panthor_vm;
struct vm_area_struct;
struct vm_fault;

int panthor_sched_init(struct panthor_device *ptdev);
void panthor_sched_unplug(struct panthor_device *ptdev);
void panthor_sched_pre_reset(struct panthor_device *ptdev);
void panthor_sched_pre_suspend(struct panthor_device *ptdev);

void panthor_sched_immediate_tick(struct panthor_device *ptdev);
void panthor_sched_disable_tick(struct panthor_device *ptdev);
void panthor_sched_enable_tick(struct panthor_device *ptdev);

void panthor_sched_report_mmu_fault(struct panthor_device *ptdev);
void panthor_sched_post_reset(struct panthor_device *ptdev, bool reset_failed);
int panthor_sched_suspend(struct panthor_device *ptdev);
void panthor_sched_resume(struct panthor_device *ptdev);

void panthor_sched_kick(struct panthor_file *pfile, u32 group_handle, u32 queue_mask);

bool panthor_sched_check_csg_suspend_and_handle_cs_fault(struct panthor_device *ptdev,
						u32 csg_suspend_id_bm);

void panthor_sched_report_fw_events(struct panthor_device *ptdev, u32 events);
void panthor_sched_cancel_fw_events_work(struct panthor_device *ptdev);
void panthor_sched_queue_tick(struct panthor_scheduler *sched, unsigned long delay);
void panthor_sched_wait_tick_kthread_idle(struct panthor_scheduler *sched);
void panthor_sched_cancel_tick_work(struct panthor_scheduler *sched);
void panthor_sched_cancel_tick_work_sync(struct panthor_scheduler *sched);

u8 panthor_sched_doorbell_id(struct panthor_file *pfile, u32 gid);
int panthor_sched_progress_timeout_kcycles_store(struct panthor_device *ptdev, u32 value);
void panthor_sched_sync_update(struct panthor_file *pfile);
void panthor_sched_sync_update_eval_blocked_groups_locked(struct panthor_file *pfile);
void panthor_sched_sync_update_now(struct panthor_file *pfile);
int panthor_sched_handle_user_io_pages_mapping(struct panthor_file *pfile,
					       struct vm_area_struct *vma);
vm_fault_t panthor_sched_handle_glb_user_output_fault(struct panthor_file *pfile,
					       struct vm_fault *vmf);
unsigned long panthor_sched_get_glb_user_output_mmap_offset(struct panthor_file *pfile);
bool panthor_sched_is_vm_groups_empty(struct list_head *vm_groups_list);
bool panthor_sched_disconnect_empty_vm_groups(struct list_head *vm_groups_list,
					      u64 min_empty_time);
unsigned long
panthor_sched_empty_csgs_reclaim_pages_count(struct panthor_device *ptdev);
unsigned long
panthor_sched_empty_csgs_reclaim_priv_bos(struct panthor_device *ptdev,
					  unsigned int nr_to_scan,
					  unsigned long *remaining);
void panthor_sched_handle_db_mirror_irq(struct panthor_device *ptdev);
void panthor_sched_handle_yield_irq(struct panthor_device *ptdev, u32 status);
int panthor_group_create(struct panthor_file *pfile,
			 struct drm_panthor_group_create *group_args,
			 struct drm_panthor_queue_create *queue_args);
int panthor_group_destroy(struct panthor_file *pfile, u32 group_handle);
int panthor_group_get_state(struct panthor_file *pfile,
			    struct drm_panthor_group_get_state *get_state,
			    struct drm_panthor_queue_event *events,
			    u32 count);
int panthor_group_pool_create(struct panthor_file *pfile);
void panthor_group_pool_destroy(struct panthor_file *pfile);
void panthor_fdinfo_gather_group_mem_info(struct panthor_file *pfile,
					  struct drm_memory_stats *stats);

void panthor_sched_send_sample_sync_blk_cnt(struct list_head *vm_groups_list);

struct drm_sched_job *
panthor_job_create(struct panthor_file *pfile,
		   u32 group_handle,
		   const struct drm_panthor_queue_submit *qsubmit,
		   u64 drm_client_id);
struct panthor_vm *panthor_job_vm(struct drm_sched_job *sched_job);
void panthor_job_put(struct drm_sched_job *job);
void panthor_job_update_resvs(struct drm_exec *exec, struct drm_sched_job *job);

void panthor_fdinfo_gather_group_samples(struct panthor_file *pfile);
void panthor_sched_prepare_for_vm_destruction(struct panthor_device *ptdev,
					      struct list_head *vm_groups_list);

void panthor_sched_register_gpu_metrics(struct panthor_device *ptdev);
void panthor_sched_deregister_gpu_metrics(struct panthor_device *ptdev);
#ifdef CONFIG_DEBUG_FS
void panthor_sched_debugfs_init(struct drm_minor *minor);
#endif
void panthor_sched_dump_vm_group_gpuq(struct panthor_device *ptdev, struct panthor_vm *vm);
void panthor_sched_signal_groups(struct panthor_device *ptdev, struct panthor_vm *vm);
int panthor_sched_set_pwroff_timer_us(struct panthor_device *ptdev, u64 value);
void panthor_sched_handle_protm_fault(struct panthor_device *ptdev);
void panthor_sched_mark_grps_in_vm_timedout(struct panthor_vm *vm);
#endif
