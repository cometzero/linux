/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2018 Marty E. Plummer <hanetzer@startmail.com> */
/* Copyright 2019 Collabora ltd. */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_GPU_H__
#define __PANTHOR_GPU_H__

#include <linux/types.h>

struct panthor_device;

int panthor_gpu_init(struct panthor_device *ptdev);
void panthor_gpu_unplug(struct panthor_device *ptdev);
void panthor_gpu_suspend(struct panthor_device *ptdev);
void panthor_gpu_resume(struct panthor_device *ptdev);

int panthor_gpu_block_power_on(struct panthor_device *ptdev,
			       const char *blk_name,
			       u32 pwron_reg, u32 pwrtrans_reg,
			       u32 rdy_reg, u64 mask, u32 timeout_us);
int panthor_gpu_block_power_off(struct panthor_device *ptdev,
				const char *blk_name,
				u32 pwroff_reg, u32 pwrtrans_reg,
				u64 mask, u32 timeout_us);

/**
 * panthor_gpu_power_on() - Power on the GPU block.
 * @ptdev: Panthor device.
 * @type: Block type to power on.
 * @mask: Sub-elements to power on.
 * @timeout_us: Timeout in microseconds.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
#define panthor_gpu_power_on(ptdev, type, mask, timeout_us) \
	panthor_gpu_block_power_on(ptdev, #type, \
				  type ## _PWRON, \
				  type ## _PWRTRANS, \
				  type ## _READY, \
				  mask, timeout_us)

/**
 * panthor_gpu_power_off() - Power off the GPU block.
 * @ptdev: Panthor device.
 * @type: Block type to power off.
 * @mask: Sub-elements to power off.
 * @timeout_us: Timeout in microseconds.
 *
 * Return: 0 on success, a negative error code otherwise.
 */
#define panthor_gpu_power_off(ptdev, type, mask, timeout_us) \
	panthor_gpu_block_power_off(ptdev, #type, \
				   type ## _PWROFF, \
				   type ## _PWRTRANS, \
				   mask, timeout_us)

void panthor_gpu_coherency_set(struct panthor_device *ptdev);
int panthor_gpu_l2_power_off(struct panthor_device *ptdev);
int panthor_gpu_l2_power_on(struct panthor_device *ptdev);
int panthor_gpu_flush_caches(struct panthor_device *ptdev,
			     u32 l2, u32 lsc, u32 other);
int panthor_gpu_pa_range_flush_caches(struct panthor_device *ptdev,
				      u64 phys, u32 nr_bytes,
				      u32 mode, bool l2, bool lsc, bool other);
void panthor_gpu_enable_protm_fault_irq_locked(struct panthor_device *ptdev);
void panthor_gpu_enable_protm_fault_irq(struct panthor_device *ptdev);
int panthor_gpu_soft_reset(struct panthor_device *ptdev);
u64 panthor_gpu_read_cycle_count(struct panthor_device *ptdev);
u64 panthor_gpu_read_timestamp(struct panthor_device *ptdev);
u64 panthor_gpu_read_timestamp_offset(struct panthor_device *ptdev);
void panthor_update_timestamp_offset(struct panthor_device *ptdev);
void panthor_read_timestamps(struct panthor_device *ptdev, struct timespec64 *cpu_ts, u64 *gpu_ts);

/**
 * panthor_gpu_db_disabled() - Check if DOORBELL is disabled.
 * @ptdev: Device.
 *
 * Return: True if MCU_CONTROL.DOORBELL_DISABLE is set.
 */
bool panthor_gpu_db_disabled(struct panthor_device *ptdev);

/**
 * panthor_gpu_enable_db() - Enable DOORBELL to MCU
 * @ptdev: Device.
 */
void panthor_gpu_enable_db(struct panthor_device *ptdev);

/**
 * panthor_gpu_db_mirror_enabled() - Check if DOORBELL_MIRROR interrupt is enabled.
 * @ptdev: Device.
 */
bool panthor_gpu_db_mirror_enabled(struct panthor_device *ptdev);

/**
 * panthor_gpu_clear_db_mirror_enabled() - Clear the variable tracking the state
 *                                         of DOORBELL_MIRROR interrupt.
 * @ptdev: Device.
 */
void panthor_gpu_clear_db_mirror_enabled(struct panthor_device *ptdev);

/**
 * panthor_gpu_enable_db_mirror_interrupt() - Enable DOORBELL_MIRROR interrupt
 * @ptdev: Device.
 *
 * Skip if the interrupt is already enabled.
 */
void panthor_gpu_enable_db_mirror_interrupt(struct panthor_device *ptdev);

/**
 * panthor_gpu_disable_db_mirror_interrupt() - Disable DOORBELL_MIRROR interrupt
 * @ptdev: Device.
 *
 * Skip if the interrupt is already disabled.
 */
void panthor_gpu_disable_db_mirror_interrupt(struct panthor_device *ptdev);

/**
 * panthor_gpu_disable_protm_fault_interrupt() - Disable GPU_PROTECTED_FAULT interrupt
 * @ptdev: Device.
 */
void panthor_gpu_disable_protm_fault_interrupt(struct panthor_device *ptdev);

#endif
