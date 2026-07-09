/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_HW_ACCESS_H_
#define _PANTHOR_GOVERNOR_HW_ACCESS_H_

#ifdef CONFIG_ARM_ARCH_TIMER
#include <asm/arch_timer.h>
#endif
#include <linux/bitfield.h>
#include <linux/io.h>

/**
 * GOV_IPA_CONTROL_GPU_ACTIVE_IDX - Index of the GPU_ACTIVE counter in the IPA_CONTROL
 * SELECT register for the CSHW unit.
 */
#define GOV_IPA_CONTROL_GPU_ACTIVE_IDX (4)

#define GOV_DISCOVER_AM_UNIT_FEATURES 0x0008
#define NR_PARTITIONS(x)	FIELD_GET(GENMASK(7, 0), x)

#define GOV_FEATURES 0x0100
#define GOV_FEATURE_IPA_CONTROL 0x1
#define GOV_FEATURE_CORE_MASK 0x2
#define GOV_FEATURES_HAS_IPA_CONTROL(gpu_features) ((gpu_features & GOV_FEATURE_IPA_CONTROL) >> 0)
#define GOV_FEATURES_HAS_CORE_MASK(gpu_features) ((gpu_features & GOV_FEATURE_CORE_MASK) >> 1)

#define GOV_CORE_MASK 0x0120

#define GOV_IPA_CONTROL 0x1000
#define GOV_IPA_CONTROL_COMMAND 0x0000
#define GOV_IPA_CONTROL_STATUS 0x0004
#define GOV_IPA_CONTROL_TIMER 0x0008

#define GOV_IPA_CONTROL_SELECT_CSHW 0x0010
#define GOV_IPA_CONTROL_SELECT_MEMSYS 0x0018
#define GOV_IPA_CONTROL_SELECT_TILER 0x0020
#define GOV_IPA_CONTROL_SELECT_SHADER 0x0028
#define GOV_IPA_CONTROL_SELECT_NEURAL 0x0030
#define GOV_IPA_CONTROL_VALUE_AW_SWITCH 0x00C0

/**
 * define GOV_IPA_CONTROL_VALUE_BASE - offset of the VALUE_n block
 * in the IPA_CONTROL register page.
 */
#define GOV_IPA_CONTROL_VALUE_BASE 0x0100

/**
 * define GOV_IPA_CONTROL_NUM_BLOCK_COUNTERS - Number of configurable counters per type of
 * block on the IPA Control interface.
 */
#define GOV_IPA_CONTROL_NUM_BLOCK_COUNTERS ((size_t)8)

/**
 * define GOV_IPA_COUNTER_SIZE - Size of a single counter in the VALUE_n array.
 */
#define GOV_IPA_COUNTER_SIZE (sizeof(u64))

/**
 * define GOV_IPA_SELECT_BLOCK_SIZE - Size of the contiguous zone corresponding
 * to one SELECT_n block type
 */
#define GOV_IPA_SELECT_BLOCK_SIZE (GOV_IPA_CONTROL_NUM_BLOCK_COUNTERS * GOV_IPA_COUNTER_SIZE)

/*
 * define GOV_IPA_CONTROL_MAX_COUNTERS - Total number of configurable counters existing
 * on the IPA Control interface.
 */
#define GOV_IPA_CONTROL_MAX_COUNTERS \
	((size_t)IPA_BLOCK_TYPE_NUM * GOV_IPA_CONTROL_NUM_BLOCK_COUNTERS)

/**
 * GOV_IPA_VALUE_OFFSET - offset of a register in the VALUE_n block
 *
 * @type: Block type
 * @idx: Position index
 */
#define GOV_IPA_VALUE_OFFSET(type, idx) \
	(GOV_IPA_CONTROL_VALUE_BASE +   \
	 (type * GOV_IPA_SELECT_BLOCK_SIZE + idx * GOV_IPA_COUNTER_SIZE))

/**
 * define GOV_IPA_SELECT_BLOCK_BASE - offset of the SELECT_n block
 * in the IPA_CONTROL register page.
 */
#define GOV_IPA_SELECT_BLOCK_BASE 0x0010

/**
 * GOV_IPA_SELECT_BLOCK_OFFSET - offset of a register in the SELECT_n block
 *
 * @block: Block type
 *
 * The counter index selection is done by 8-bit clumps in the SELECT_n register.
 */
#define GOV_IPA_SELECT_BLOCK_OFFSET(block) (GOV_IPA_SELECT_BLOCK_BASE + (sizeof(u64) * block))

#define gpu_write(dev, reg, data) \
	writel(data, (dev)->iomem + (reg))

#define gpu_read(dev, reg) \
	readl((dev)->iomem + (reg))

#define gpu_read64_sync(dev, reg_lo) \
	({ \
		u32 lo, hi1, hi2; \
		const u64 reg_hi = reg_lo + 4; \
		do { \
			hi1 = readl((dev)->iomem + (reg_hi)); \
			lo = readl((dev)->iomem + (reg_lo)); \
			hi2 = readl((dev)->iomem + (reg_hi)); \
		} while (hi1 != hi2); \
		lo | ((u64)hi2 << 32u); \
	})

#define gpu_write64(dev, reg_lo, data) \
	do { \
		gpu_write(dev, reg_lo, data & GENMASK_ULL(31, 0)); \
		gpu_write(dev, reg_lo + 4, data >> 32); \
	} while (0)

#define gpu_readq(addr) ((u64)readl(addr) | ((u64)readl(addr + 4) << 32))

#define gpu_writeq(val, addr)                                \
	do {                                                  \
		u64 __val = (u64)val;                         \
		writel((u32)(__val & 0xFFFFFFFF), addr); \
		writel((u32)(__val >> 32), addr + 4);    \
	} while (0)

#endif /* _PANTHOR_GOVERNOR_HW_ACCESS_H_ */
