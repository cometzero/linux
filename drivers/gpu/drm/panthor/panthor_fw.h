/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_MCU_H__
#define __PANTHOR_MCU_H__

#include <linux/types.h>
#include <linux/spinlock.h>

#include "panthor_fw_common.h"

struct drm_minor;
struct panthor_device;
struct panthor_kernel_bo;

/* CSG_DVS_BUF_BUFFER register */
#define CSG_DVS_BUF_POINTER_GET(x)		((x) & GENMASK_ULL(63, 12))
#define CSG_DVS_BUF_SIZE_GET(x)			((x) & GENMASK(11, 0))


/* CS_{FAULT/FATAL}STATUS register subfields. */
#define CS_EXCEPTION_TYPE(x)			((x) & GENMASK(7, 0))
#define CS_EXCEPTION_DATA(x)			(((x) >> 8) & GENMASK(23, 0))
#define CS_EXCEPTION_ACCESS_TYPE(x)		(((x) >> 8) & GENMASK(1, 0))
#define CS_EXCEPTION_SOURCE_ID(x)		(((x) >> 16) & GENMASK(16, 0))

enum panthor_fw_halt_status {
	PANTHOR_FW_HALT_OK = 0,
	PANTHOR_FW_HALT_ON_PANIC = 0x4e,
	PANTHOR_FW_HALT_ON_WATCHDOG_EXPIRATION = 0x4f,
};

u32 panthor_fw_csf_version(struct panthor_device *ptdev);

struct panthor_vm *panthor_fw_vm(struct panthor_device *ptdev);

void panthor_fw_pre_reset(struct panthor_device *ptdev, bool on_hang);
int panthor_fw_post_reset(struct panthor_device *ptdev);

static inline void panthor_fw_suspend(struct panthor_device *ptdev)
{
	panthor_fw_pre_reset(ptdev, false);
}

static inline int panthor_fw_resume(struct panthor_device *ptdev)
{
	return panthor_fw_post_reset(ptdev);
}

void panthor_fw_mcu_status_changed(struct panthor_device *ptdev);

bool panthor_fw_trace_is_active(struct panthor_device *ptdev);
int panthor_fw_set_trace_mask(struct panthor_device *ptdev, u32 mask);
int panthor_fw_unset_trace_mask(struct panthor_device *ptdev, u32 mask);
int panthor_fw_enable_trace(struct panthor_device *ptdev);
void panthor_fw_disable_trace(struct panthor_device *ptdev);
void panthor_fw_suspend_trace(struct panthor_device *ptdev);
void panthor_fw_resume_trace(struct panthor_device *ptdev);

int panthor_fw_init(struct panthor_device *ptdev);
void panthor_fw_unplug(struct panthor_device *ptdev);
void panthor_fw_debugfs_init(struct drm_minor *minor);

void panthor_fw_set_hanged(struct panthor_device *ptdev, bool value);
bool panthor_fw_is_hanging(struct panthor_device *ptdev);

int panthor_fw_gpu_suspend(struct panthor_device *ptdev);
bool panthor_yield_enabled(struct panthor_device *ptdev);
int panthor_fw_glb_iface_input_idle_timer_set_ns(struct panthor_device *ptdev,
						 u64 value_ns);
void panthor_fw_dump_trace_buffer(struct panthor_device *ptdev);
struct page *panthor_fw_get_glb_user_output_block_page(struct panthor_device *ptdev);
struct page *panthor_fw_get_dummy_glb_user_output_block_page(struct panthor_device *ptdev);

struct panthor_kernel_bo *
panthor_fw_alloc_ctx_priv_mem(struct panthor_device *ptdev);
struct panthor_kernel_bo *
panthor_fw_alloc_ctx_input_mem(struct panthor_device *ptdev);
void panthor_fw_update_sync_buf_entry_in_ctx_input_iface(struct panthor_device *ptdev,
				struct panthor_kernel_bo *ctx_input_kbo, u32 index, u64 val);
void panthor_fw_update_sync_pages_cnt_in_ctx_input_iface(struct panthor_device *ptdev,
				struct panthor_kernel_bo *ctx_input_kbo, u32 count);
void panthor_fw_pmode_exit_sync(struct panthor_device *ptdev);
int panthor_fw_pmode_exit_wait_event_timeout(struct panthor_device *ptdev);
#endif
