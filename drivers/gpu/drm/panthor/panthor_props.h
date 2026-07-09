/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_PROPS_H__
#define __PANTHOR_PROPS_H__

struct panthor_device;

/**
 * struct panthor_props - Parsed GPU properties
 */
struct panthor_props {
	/** @shader_core_count: Number of shader cores present */
	u8 shader_core_count;

	/** @mmu_va_bits: Number of bits supported in virtual addresses */
	u8 mmu_va_bits;

	/** @mmu_pa_bits: Number of bits supported in physical addresses */
	u8 mmu_pa_bits;

	/** @mmu_as_count: Number of address spaces present */
	u8 mmu_as_count;

	/** @l2_line_size: L2 cache line size */
	u8 l2_line_size;

	/** @shader_present: Shader present. Updated on each register read. */
	u64 shader_present;

	/** @neural_present:  Neural Accelerator present. Updated on each register read. */
	u64 neural_present;
};

int panthor_props_load(struct panthor_device *ptdev);

int panthor_props_init(struct panthor_device *ptdev);

#endif /* __PANTHOR_PROPS_H__ */
