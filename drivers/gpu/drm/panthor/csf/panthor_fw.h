/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */

#ifndef __PANTHOR_CSF_FW_H__
#define __PANTHOR_CSF_FW_H__

#include <linux/types.h>
#include <linux/spinlock.h>

struct panthor_device;
struct panthor_kernel_bo;

struct panthor_csf_fw_global_iface;
struct panthor_csf_fw_csg_iface;
struct panthor_csf_fw_cs_iface;

struct panthor_csf_fw_global_iface *
panthor_csf_fw_get_glb_iface(struct panthor_device *ptdev);

struct panthor_csf_fw_csg_iface *
panthor_csf_fw_get_csg_iface(struct panthor_device *ptdev, u32 csg_slot);

struct panthor_csf_fw_cs_iface *
panthor_csf_fw_get_cs_iface(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot);

const struct panthor_csf_fw_cs_output_iface *
panthor_csf_fw_get_cs_iface_output(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot);

int panthor_csf_fw_csg_wait_acks(struct panthor_device *ptdev, u32 csg_id, u32 req_mask,
			     u32 *acked, u32 timeout_ms, u32 csg_suspend_id_bm);

int panthor_csf_fw_glb_wait_acks(struct panthor_device *ptdev, u32 req_mask, u32 *acked,
			     u32 timeout_ms);

void panthor_csf_fw_ring_csg_doorbells(struct panthor_device *ptdev, u32 csg_slot);

struct panthor_kernel_bo *
panthor_csf_fw_alloc_suspend_buf_mem(struct panthor_device *ptdev, size_t size);
struct panthor_kernel_bo *
panthor_csf_fw_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev, size_t size);
struct panthor_kernel_bo *
panthor_csf_fw_alloc_csg_user_io_mem(struct panthor_device *ptdev);

void panthor_csf_fw_init_iface_ops(struct panthor_device *ptdev);

u32 panthor_csf_fw_conv_timeout(struct panthor_device *ptdev, u64 timeout_ns);

#ifndef CONFIG_DRM_PANTHOR_FW_SCHED
//FIXEME: Remove once other panthor layers updated with FW abstraction
#define panthor_fw_ringbuf_input_iface panthor_csf_fw_ringbuf_input_iface
#define panthor_fw_ringbuf_output_iface panthor_csf_fw_ringbuf_output_iface
#define panthor_fw_cs_control_iface panthor_csf_fw_cs_control_iface
#define panthor_fw_cs_input_iface panthor_csf_fw_cs_input_iface
#define panthor_fw_cs_output_iface panthor_csf_fw_cs_output_iface
#define panthor_fw_csg_control_iface panthor_csf_fw_csg_control_iface
#define panthor_fw_csg_input_iface panthor_csf_fw_csg_input_iface
#define panthor_fw_csg_output_iface panthor_csf_fw_csg_output_iface
#define panthor_fw_global_control_iface panthor_csf_fw_global_control_iface
#define panthor_fw_global_input_iface panthor_csf_fw_global_input_iface
#define panthor_fw_global_output_iface panthor_csf_fw_global_output_iface
#define panthor_fw_cs_iface panthor_csf_fw_cs_iface
#define panthor_fw_csg_iface panthor_csf_fw_csg_iface
#define panthor_fw_global_idle_timer panthor_csf_fw_global_idle_timer
#define panthor_fw_global_iface panthor_csf_fw_global_iface
#define panthor_fw_iface panthor_csf_fw_iface
#define panthor_fw_get_glb_iface panthor_csf_fw_get_glb_iface

#define panthor_fw_get_csg_iface panthor_csf_fw_get_csg_iface
#define panthor_fw_get_cs_iface panthor_csf_fw_get_cs_iface
#define panthor_fw_get_cs_iface_output panthor_csf_fw_get_cs_iface_output
#define panthor_fw_csg_wait_acks panthor_csf_fw_csg_wait_acks
#define panthor_fw_glb_wait_acks panthor_csf_fw_glb_wait_acks
#define panthor_fw_ring_csg_doorbells panthor_csf_fw_ring_csg_doorbells
#define panthor_fw_alloc_suspend_buf_mem panthor_csf_fw_alloc_suspend_buf_mem
#define panthor_fw_alloc_protm_suspend_buf_mem panthor_csf_fw_alloc_protm_suspend_buf_mem
#define panthor_fw_alloc_csg_user_io_mem panthor_csf_fw_alloc_csg_user_io_mem
#endif

#endif
