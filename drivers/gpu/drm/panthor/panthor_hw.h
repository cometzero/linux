/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_HW_H__
#define __PANTHOR_HW_H__

struct panthor_device;

/**
 * enum panthor_hw_feature - Bit position of each HW feature
 *
 * Used to define GPU specific features based on the GPU architecture ID.
 * New feature flags will be added with support for newer GPU architectures.
 */
enum panthor_hw_feature {
	/** @PANTHOR_HW_FEATURE_GPU_DISCOVER: GPU has the GPU_DISCOVER register page. */
	PANTHOR_HW_FEATURE_GPU_DISCOVER,

	/**
	 * @PANTHOR_HW_FEATURE_GPU_CTRL_CACHE_FLUSH_PA_RANGE:
	 * HW supports GPU_COMMAND.FLUSH_CACHE_PA_RANGE.
	 */
	PANTHOR_HW_FEATURE_GPU_CTRL_CACHE_FLUSH_PA_RANGE,

	/** @PANTHOR_HW_FEATURE_PWR_CONTROL: HW supports the PWR_CONTROL interface. */
	PANTHOR_HW_FEATURE_PWR_CONTROL,

	/** @PANTHOR_HW_FEATURE_YIELD: HW supports yielding the GPU via FW */
	PANTHOR_HW_FEATURE_YIELD,

	/** @PANTHOR_HW_FEATURE_PRFCNT_FEATURES: HW has PRFCNT_FEATURES register */
	PANTHOR_HW_FEATURE_PRFCNT_FEATURES,

	/** @PANTHOR_HW_FEATURE_NX: HW has support for NX cores */
	PANTHOR_HW_FEATURE_NX,

	/** @PANTHOR_HW_FEATURE_SOI: HW supports sleep-on-idle */
	PANTHOR_HW_FEATURE_SOI,

	/** @PANTHOR_HW_FEATURE_FW_SCHED: HW supports scheduling command streams via FW */
	PANTHOR_HW_FEATURE_FW_SCHED,

	/** @PANTHOR_HW_FEATURE_MULTIPARTITION: HW supports partitioning */
	PANTHOR_HW_FEATURE_MULTIPARTITION,

	/** @PANTHOR_HW_FEATURE_SYSC_ALLOC_HINTS: HW supports SYSC_ALLOC hints */
	PANTHOR_HW_FEATURE_SYSC_ALLOC_HINTS,

	/** @PANTHOR_HW_FEATURES_END: Must be last. */
	PANTHOR_HW_FEATURES_END
};

/**
 * enum panthor_hw_issue - Bit position of each HW issue
 *
 * Used to define GPU specific issues based on the GPU architecture ID.
 */
enum panthor_hw_issue {
	/**
	 * @PANTHOR_HW_ISSUE_3886865: GPU has the GPU_DISCOVER register page.
	 *
	 * HW issue where the CSF prefetcher causes page faults by accessing memory
	 * beyond the limits of the ringbuffer.
	 */
	PANTHOR_HW_ISSUE_3886865,

	/**
	 * @PANTHOR_HW_ISSUE_2425029:
	 *
	 * Cache flush incorrectly reported as completed when shader core is powered down
	 */
	PANTHOR_HW_ISSUE_2425029,

	/**
	 * @PANTHOR_HW_ISSUE_3935038:
	 *
	 * Use of the SHADER_CORE_ENABLE input can result in the system reporting
	 * the incorrect GPU_ID.
	 */
	PANTHOR_HW_ISSUE_3935038,

	/**
	 * @PANTHOR_HW_ISSUE_3973992:
	 *
	 * Incorrect fault response data for GPU cacheability/shareability faults.
	 */
	PANTHOR_HW_ISSUE_3973992,

	/**
	 * @PANTHOR_HW_ISSUE_4275983:
	 *
	 * Texture unit ignores Image region dependencies for planes having a
	 * pointer value between 1 and 63.
	 */
	PANTHOR_HW_ISSUE_4275983,

	/**
	 * @PANTHOR_HW_ISSUE_4112260:
	 *
	 * Transaction Elimination might incorrectly eliminate a valid AFBC wide tile
	 * due to a CRC collision.
	 */
	PANTHOR_HW_ISSUE_4112260,

	/** @PANTHOR_HW_ISSUES_END: Must be last. */
	PANTHOR_HW_ISSUES_END
};


struct panthor_hw_irq_regmap {
	/** @name:  IRQ name in devicetree */
	const char *name;

	/** @base: Base address of IRQ register block */
	const u64 base;
};

/**
 * struct panthor_hw_regmap - Register offsets for specific register blocks
 */
struct panthor_hw_regmap {
	/** @mmu_control_base: Base address of MMU_CONTROL */
	const u64 mmu_control_base;
#define MMU_CTRL_REG(__ptdev, __reg) \
	((__ptdev)->hw->map.mmu_control_base + (__reg))

	/** @mmu_as_base: Base address of MMU address space 0 */
	const u64 mmu_as_base;

	/** @mmu_as_stride: Address offset between subsequent MMU address spaces */
	const u64 mmu_as_stride;
#define MMU_AS_REG(__ptdev, __as, __reg) \
	((__ptdev)->hw->map.mmu_as_base + ((__ptdev)->hw->map.mmu_as_stride * __as) + (__reg))

	/** @mcu_control_base: Base address of MCU_CONTROL */
	const u64 mcu_control_base;
#define MCU_CTRL_REG(__ptdev, __reg) \
	((__ptdev)->hw->map.mcu_control_base + (__reg))

	/** @gpu_control_base: Base address of GPU_CONTROL */
	const u64 gpu_control_base;
#define GPU_CTRL_REG(__ptdev, __reg) \
	((__ptdev)->hw->map.gpu_control_base + (__reg))

	/** @pwr_control_base: Base address of PWR_CONTROL */
	const u64 pwr_control_base;
#define PWR_CTRL_REG(__ptdev, __reg) \
	((__ptdev)->hw->map.pwr_control_base + (__reg))

	/** @gpu_irq: GPU IRQ regmap */
	const struct panthor_hw_irq_regmap gpu_irq;
#define GPU_IRQ_REG(__ptdev, __reg) \
	((__ptdev)->hw->map.gpu_irq.base + (__reg))

	/** @job_irq: JOB IRQ regmap */
	const struct panthor_hw_irq_regmap job_irq;
#define JOB_IRQ_REG(__ptdev, __reg) \
	((__ptdev)->hw->map.job_irq.base + (__reg))

	/** @mmu_irq: MMU IRQ regmap */
	const struct panthor_hw_irq_regmap mmu_irq;
#define MMU_IRQ_REG(__ptdev, __reg) \
	((__ptdev)->hw->map.mmu_irq.base + (__reg))

	/** @pwr_irq: PWR IRQ regmap */
	const struct panthor_hw_irq_regmap pwr_irq;
#define PWR_IRQ_REG(__ptdev, __reg) \
	((__ptdev)->hw->map.pwr_irq.base + (__reg))
};

/**
 * struct panthor_hw_ops - HW operations that are specific to a GPU
 */
struct panthor_hw_ops {
	/** @soft_reset: Soft reset function pointer */
	int (*soft_reset)(struct panthor_device *ptdev);

	/** @l2_power_off: L2 power off function pointer */
	int (*l2_power_off)(struct panthor_device *ptdev);

	/** @l2_power_on: L2 power on function pointer */
	int (*l2_power_on)(struct panthor_device *ptdev);

	/** @hw_ctrls_init: HW control init function pointer. */
	int (*hw_ctrls_init)(struct panthor_device *ptdev);

	/** @hw_ctrls_apply: HW control apply function pointer. */
	void (*hw_ctrls_apply)(struct panthor_device *ptdev);

	/** @fault_source_show: Function pointer to a arch-specific decoder of Source Id. */
	void (*fault_source_show)(struct panthor_device *ptdev, u32 source_id, u32 access_type);
};

/**
 * struct panthor_hw - GPU specific register mapping and functions
 */
struct panthor_hw {
	/** @arch_id: Architecture id to match against */
	u32 arch_id;

	/** @arch_mask: Mask for architecture id comparison */
	u32 arch_mask;

	/** @features: Bitmap containing panthor_hw_feature */
	DECLARE_BITMAP(features, PANTHOR_HW_FEATURES_END);

	/** @issues: Bitmap containing panthor_hw_issue */
	DECLARE_BITMAP(issues, PANTHOR_HW_ISSUES_END);

	/** @map: Panthor regmap */
	struct panthor_hw_regmap map;

	/** @ops: Panthor HW specific operations */
	struct panthor_hw_ops ops;

	/** @ctrls: Panthor HW control registers */
	struct {
		u64 nx_ctrl;
	} ctrls;
};

void panthor_hw_gpu_parse_gpu_id(struct panthor_device *ptdev, u64 gpu_id64);

int panthor_hw_init(struct panthor_device *ptdev);

int panthor_hw_late_init(struct panthor_device *ptdev);

void panthor_hw_resume(struct panthor_device *ptdev);

void panthor_hw_post_reset(struct panthor_device *ptdev);

bool panthor_hw_has_feature(struct panthor_device *ptdev,
			 enum panthor_hw_feature feature);

void panthor_hw_disable_feature(struct panthor_device *ptdev,
				enum panthor_hw_feature feature);

bool panthor_hw_has_issue(struct panthor_device *ptdev,
			  enum panthor_hw_issue hw_issue);

u64 panthor_hw_get_shader_present(struct panthor_device *ptdev);

u64 panthor_hw_get_neural_present(struct panthor_device *ptdev);

#endif /* __PANTHOR_HW_H__ */
