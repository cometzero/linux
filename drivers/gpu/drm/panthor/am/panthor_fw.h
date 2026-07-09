/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_AM_FW_H__
#define __PANTHOR_AM_FW_H__

#include <linux/types.h>
#include <linux/spinlock.h>

struct panthor_device;
struct panthor_kernel_bo;
struct panthor_vm;

struct panthor_am_fw_global_iface;
struct panthor_am_fw_csg_iface;
struct panthor_am_fw_cs_input_iface;
struct panthor_am_fw_cs_output_iface;
struct panthor_am_fw_global_user_output_iface;

struct panthor_am_fw_global_iface *
panthor_am_fw_get_glb_iface(struct panthor_device *ptdev);

struct panthor_am_fw_csg_iface *
panthor_am_fw_get_csg_iface(struct panthor_device *ptdev, u32 csg_slot);

struct panthor_am_fw_cs_input_iface *
panthor_am_fw_get_cs_iface_input(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot);

struct panthor_am_fw_cs_output_iface *
panthor_am_fw_get_cs_iface_output(struct panthor_device *ptdev, u32 csg_slot, u32 cs_slot);

/**
 * panthor_fw_glb_wait_acks_with_condition() - Variant of panthor_fw_glb_wait_acks.
 * @ptdev: Device.
 * @req_mask: Mask of requests to wait for.
 * @acked: Pointer to field that's updated with the acked requests.
 * @timeout_ms: Timeout expressed in milliseconds.
 * @condition: function to check.
 *
 * This function returns 0 if *acked == req_mask or @condition is true.
 *
 * Return: 0 on success, -ETIMEDOUT otherwise.
 */
int panthor_fw_glb_wait_acks_with_condition(struct panthor_device *ptdev,
			     u32 req_mask, u32 *acked, u32 timeout_ms,
			     bool (*condition)(struct panthor_device *));
/**
 * panthor_am_fw_csg_wait_acks() - Wait for command stream group requests to be acknowledged.
 * @ptdev: Device.
 * @csg_id: CSG slot ID.
 * @req_mask: Mask of requests to wait for.
 * @acked: Pointer to field that's updated with the acked requests.
 * If the function returns 0, *acked == req_mask.
 * @timeout_ms: Timeout expressed in milliseconds.
 * @csg_slot_suspend: Suspending CSG slot ID + 1.
 *
 * Return: 0 on success, -ETIMEDOUT otherwise.
 */
int panthor_am_fw_csg_wait_acks(struct panthor_device *ptdev, u32 csg_id, u32 req_mask,
			     u32 *acked, u32 timeout_ms, u32 csg_slot_suspend);

/**
 * panthor_am_fw_glb_wait_acks() - Wait for global requests to be acknowledged.
 * @ptdev: Device.
 * @req_mask: Mask of requests to wait for.
 * @acked: Pointer to field that's updated with the acked requests.
 * If the function returns 0, *acked == req_mask.
 * @timeout_ms: Timeout expressed in milliseconds.
 *
 * Return: 0 on success, -ETIMEDOUT otherwise.
 */
int panthor_am_fw_glb_wait_acks(struct panthor_device *ptdev, u32 req_mask, u32 *acked,
			     u32 timeout_ms);

int panthor_am_fw_set_glb_pwroff_timer_for_delegation(struct panthor_device *ptdev);
int panthor_am_fw_set_glb_pwroff_timer_for_retraction(struct panthor_device *ptdev);
void panthor_am_fw_ring_csg_doorbells(struct panthor_device *ptdev, u32 csg_slot);
void panthor_am_fw_update_glb_page_for_csg_db(struct panthor_device *ptdev, u32 csg_id);

struct panthor_kernel_bo *
panthor_am_fw_alloc_suspend_buf_mem(struct panthor_device *ptdev);
struct panthor_kernel_bo *
panthor_am_fw_alloc_protm_suspend_buf_mem(struct panthor_device *ptdev);
struct panthor_kernel_bo *
panthor_am_fw_alloc_csg_user_io_mem(struct panthor_device *ptdev);
int panthor_am_fw_map_csg_user_io_mem(struct panthor_device *ptdev,
				   struct panthor_kernel_bo *kbo, u32 csg_slot);
void panthor_am_fw_unmap_csg_user_io_mem(struct panthor_device *ptdev,
				      struct panthor_kernel_bo *kbo, u32 csg_slot);
struct panthor_kernel_bo *
panthor_am_fw_alloc_csg_iface_mem(struct panthor_device *ptdev);
int panthor_am_fw_map_csg_iface_mem(struct panthor_device *ptdev,
				    struct panthor_kernel_bo *kbo, u32 csg_slot);
void panthor_am_fw_unmap_csg_iface_mem(struct panthor_device *ptdev, u32 csg_slot);
int panthor_am_fw_map_suspend_buf_mem(struct panthor_device *ptdev,
				   struct panthor_kernel_bo *kbo, u32 csg_slot,
				   bool is_protected);
void panthor_am_fw_unmap_suspend_buf_mem(struct panthor_device *ptdev,
				    struct panthor_kernel_bo *kbo, u32 csg_slot,
				    bool is_protected);

int panthor_fw_map_csg_ctx_mem(struct panthor_device *ptdev,
			       struct panthor_vm *vm);
void panthor_fw_unmap_csg_ctx_mem(struct panthor_device *ptdev,
				  struct panthor_vm *vm, int as_id);

u32 panthor_am_fw_conv_timeout(struct panthor_device *ptdev, u64 timeout_ns);

/**
 * panthor_fw_enable_idle_timer() - Enable GPU idle timer
 * @ptdev: Device.
 *
 * If necessary caller should check if MCU FW has acknowledged for the request.
 */
void panthor_fw_enable_idle_timer(struct panthor_device *ptdev);

/**
 * panthor_fw_disable_idle_timer() - Disable GPU idle timer
 * @ptdev: Device.
 *
 * If necessary caller should check if MCU FW has acknowledged for the request.
 */
void panthor_fw_disable_idle_timer(struct panthor_device *ptdev);

/**
 * panthor_fw_wakeup_mcu_from_sleep() - Wake up MCU out of SLEEP.
 * @ptdev: Device.
 *
 * This function needs to be called to get MCU FW out of SLEEP
 * in respondse to DB mirror interrupt or suspend request.
 * Caller must acquire scheduler lock.
 */
void panthor_fw_wakeup_mcu_from_sleep(struct panthor_device *ptdev);

/**
 * panthor_fw_wait_mcu_status_halted() - Wait for MCU_STATUS to become HALT
 * @ptdev: Device.
 *
 * Return: 0 if MCU_STATUS becomes HALT. negative error code otherwise
 */
int panthor_fw_wait_mcu_status_halted(struct panthor_device *ptdev);

/**
 * panthor_fw_gpu_is_in_sleep() - Check if GPU is in SLEEP.
 * @ptdev: Device.
 *
 * In case MCU has halted use this function to check whether GPU is in SLEEP.
 *
 * Return: True if GLB_ACK.STATE is SLEEP
 */
bool panthor_fw_gpu_is_in_sleep(struct panthor_device *ptdev);

u32 panthor_am_fw_get_idle_timer_config(struct panthor_device *ptdev);
bool panthor_am_fw_gpu_suspended(struct panthor_device *ptdev);

/**
 * panthor_am_fw_toggle_ping_req() - Trigger a PING_REQ to the firmware.
 * @ptdev: Device.
 *
 * Return:
 *  0 on success,
 *  -ETIMEDOUT if the ping request fails to trigger or is not acknowledged.
 */
int panthor_am_fw_toggle_ping_req(struct panthor_device *ptdev);

void panthor_am_fw_init_iface_ops(struct panthor_device *ptdev);
bool panthor_am_fw_mcu_active(struct panthor_device *ptdev);
int panthor_am_fw_update_glb_pwroff_timer(struct panthor_device *ptdev, u64 timer_us);
struct panthor_am_fw_global_user_output_iface *
panthor_am_fw_get_global_user_output_iface(struct panthor_device *ptdev);

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
// FIXME: Remove below macros once othr panthor layers aligned with FW abstraction
#define panthor_fw_ringbuf_input_iface panthor_am_fw_ringbuf_input_iface
#define panthor_fw_ringbuf_output_iface panthor_am_fw_ringbuf_output_iface
#define panthor_fw_cs_control_iface panthor_am_fw_cs_control_iface
#define panthor_fw_cs_input_iface panthor_am_fw_cs_input_iface
#define panthor_fw_cs_output_iface panthor_am_fw_cs_output_iface
#define panthor_fw_csg_input_iface panthor_am_fw_csg_input_iface
#define panthor_fw_csg_output_iface panthor_am_fw_csg_output_iface
#define panthor_fw_global_control_iface panthor_am_fw_global_control_iface
#define panthor_fw_global_input_iface panthor_am_fw_global_input_iface
#define panthor_fw_global_output_iface panthor_am_fw_global_output_iface
#define panthor_fw_csg_iface panthor_am_fw_csg_iface
#define panthor_fw_csg_set_input_iface panthor_am_fw_csg_set_input_iface
#define panthor_fw_global_idle_timer panthor_am_fw_global_idle_timer
#define panthor_fw_global_iface panthor_am_fw_global_iface
#define panthor_fw_get_glb_iface panthor_am_fw_get_glb_iface
#define panthor_fw_get_csg_iface panthor_am_fw_get_csg_iface
#define panthor_fw_get_cs_iface_input panthor_am_fw_get_cs_iface_input
#define panthor_fw_get_cs_iface_output panthor_am_fw_get_cs_iface_output
#define panthor_fw_csg_wait_acks panthor_am_fw_csg_wait_acks
#define panthor_fw_glb_wait_acks panthor_am_fw_glb_wait_acks
#define panthor_fw_ring_csg_doorbells  panthor_am_fw_ring_csg_doorbells
#define panthor_fw_update_glb_page_for_csg_db panthor_am_fw_update_glb_page_for_csg_db
#define panthor_fw_alloc_suspend_buf_mem panthor_am_fw_alloc_suspend_buf_mem
#define panthor_fw_alloc_protm_suspend_buf_mem panthor_am_fw_alloc_protm_suspend_buf_mem
#define panthor_fw_alloc_csg_user_io_mem panthor_am_fw_alloc_csg_user_io_mem
#define panthor_fw_map_csg_user_io_mem panthor_am_fw_map_csg_user_io_mem
#define panthor_fw_unmap_csg_user_io_mem panthor_am_fw_unmap_csg_user_io_mem
#define panthor_fw_map_suspend_buf_mem panthor_am_fw_map_suspend_buf_mem
#define panthor_fw_unmap_suspend_buf_mem panthor_am_fw_unmap_suspend_buf_mem
#define panthor_fw_gpu_suspended panthor_am_fw_gpu_suspended
#endif
#endif
