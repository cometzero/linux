// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>


#include "panthor_system_drv.h"
#include "am/panthor_am_discover.h"

#include "panthor_assign.h"

#define CREATE_TRACE_POINTS
#include "panthor_system_trace.h"

/**
 * enum panthor_sys_irq_state - IRQ state
 */
enum panthor_sys_irq_state {
	/** @PANTHOR_SYS_IRQ_STATE_ACTIVE: IRQ is active and ready to process events. */
	PANTHOR_SYS_IRQ_STATE_ACTIVE = 0,
	/** @PANTHOR_SYS_IRQ_STATE_PROCESSING: IRQ is currently processing events. */
	PANTHOR_SYS_IRQ_STATE_PROCESSING,
	/** @PANTHOR_SYS_IRQ_STATE_SUSPENDED: IRQ is suspended. */
	PANTHOR_SYS_IRQ_STATE_SUSPENDED,
	/** @PANTHOR_SYS_IRQ_STATE_SUSPENDING: IRQ is being suspended. */
	PANTHOR_SYS_IRQ_STATE_SUSPENDING,
};

union panthor_l2c_slice_hash {
	u32 v15[L2C_SLICE_HASH_COUNT];
};

struct panthor_system_config_regs {
	u32 amba_enable;
	u32 l2_config;
	u64 csf_config[2];
	u64 shader_config[2];
	u64 tiler_config[2];
	u64 l2_mmu_config[2];
	u64 neural_config[2];
	union panthor_l2c_slice_hash l2c_slice_hash;
};

struct panthor_system_regs {
	u64 am_config[2];
	u32 config_reg_count;
	struct panthor_system_config_regs *config_regs;
};

struct panthor_system_dt_config {
	u32 base_addr;
	u8 coherency_protocol;
	bool write_no_snoop_full_transaction;
	u8 pbha_propagate_bits;
	bool l2c_slice_hash_enable;
	union panthor_l2c_slice_hash l2c_slice_hash;
};

struct panthor_system {
	struct device *dev;
	void __iomem *iomem;
	struct panthor_am_discover props;

	atomic_t initialized;

	struct {
		int num;
		int flags;
		u64 mask;
		spinlock_t mask_lock;
		atomic_t state;
	} irq;

	struct regulator *regulator;
	struct clk *clk;

	u32 config_count;
	struct panthor_system_dt_config *configs;

	struct panthor_system_regs regs;

	struct panthor_assign *assign;
};

static void panthor_system_irq_clear(struct panthor_system *system, u64 mask)
{
	if (panthor_am_has_multi_partition(&system->props)) {
		gpu_write64(system->iomem, AM_IRQ_CLEAR_AE, mask);
		return;
	}
	gpu_write64(system->iomem, AM_IRQ_CLEAR, mask);
}

static void panthor_system_irq_resume(struct panthor_system *system)
{
	guard(spinlock_irqsave)(&system->irq.mask_lock);

	atomic_set(&system->irq.state, PANTHOR_SYS_IRQ_STATE_ACTIVE);
	gpu_write64(system->iomem, AM_IRQ_MASK, system->irq.mask);
}

static void panthor_system_irq_suspend(struct panthor_system *system)
{
	scoped_guard(spinlock_irqsave, &system->irq.mask_lock) {
		atomic_set(&system->irq.state, PANTHOR_SYS_IRQ_STATE_SUSPENDING);
		gpu_write64(system->iomem, AM_IRQ_MASK, 0);
	}
	synchronize_irq(system->irq.num);
	atomic_set(&system->irq.state, PANTHOR_SYS_IRQ_STATE_SUSPENDED);
}

static inline void panthor_system_irq_enable_events(struct panthor_system *system, u32 mask)
{
	guard(spinlock_irqsave)(&system->irq.mask_lock);
	system->irq.mask |= mask;

	if (atomic_read(&system->irq.state) == PANTHOR_SYS_IRQ_STATE_ACTIVE)
		gpu_write64(system->iomem, AM_IRQ_MASK, system->irq.mask);
}

static inline void panthor_system_irq_disable_events(struct panthor_system *system, u32 mask)
{
	guard(spinlock_irqsave)(&system->irq.mask_lock);
	system->irq.mask &= ~mask;

	if (atomic_read(&system->irq.state) == PANTHOR_SYS_IRQ_STATE_ACTIVE)
		gpu_write64(system->iomem, AM_IRQ_MASK, system->irq.mask);
}

static irqreturn_t panthor_system_irq_raw_handler(int irq, void *data)
{
	struct panthor_system *system = data;
	u64 irq_status;

	irq_status = gpu_read64(system->iomem, AM_IRQ_STATUS);
	if (!irq_status)
		return IRQ_NONE;

	/* Process IRQs */
	if (irq_status & AM_IRQ_RESET_COMPLETED)
		dev_dbg(system->dev, "AM_SYSTEM_IRQ: RESET_COMPLETED");

	if (irq_status & AM_IRQ_INVALID_COMMAND)
		dev_err(system->dev, "AM_SYSTEM_IRQ: INVALID_COMMAND");

	if (irq_status & AM_IRQ_INVALID_ACCESS_MASK)
		dev_dbg(system->dev, "AM_SYSTEM_IRQ: AW_INVALID_ACCESS (0x%lx)",
			AM_IRQ_INVALID_ACCESS(irq_status));

	panthor_system_irq_clear(system, irq_status);
	return IRQ_HANDLED;
}

static struct regulator *panthor_system_regulator_init(struct device *dev)
{
	struct regulator *regulator = NULL;
	const char *regulator_name = NULL;
	int ret;

	ret = of_property_count_strings(dev->of_node, "clock-names");

	if (ret == -EINVAL) {
		dev_err(dev, "clock-names does not exist");
		return ERR_PTR(ret);
	} else if (unlikely((ret == -ENODATA) || (ret == -EILSEQ))) {
		dev_err(dev, "clock-names does not have valid value: %d", ret);
		return ERR_PTR(ret);
	} else if (unlikely(ret != 1)) {
		dev_err(dev,
			"Invalid number of clocks and regulators: %d. Expecting one pair per instance",
			ret);
		return ERR_PTR(-EINVAL);
	}

	ret = of_property_read_string_index(dev->of_node, "clock-names", 0,
					    &regulator_name);
	if (unlikely(ret)) {
		dev_err(dev, "failed to get string from clock-names: %d", ret);
		return ERR_PTR(ret);
	}

	regulator = devm_regulator_get_optional(dev, regulator_name);
	if (IS_ERR(regulator)) {
		ret = PTR_ERR(regulator);
		if (ret == -ENODEV) {
			regulator = NULL;
			dev_info(dev, "Regulator (%s-supply) not found",
				 regulator_name);
		} else
			dev_err(dev, "Failed to get (%s-supply) with err = %d",
				regulator_name, ret);
	}

	return regulator;
}

static int panthor_system_regulator_resume(struct panthor_system *system)
{
	int ret;

	if (!system->regulator)
		return 0;

	ret = regulator_enable(system->regulator);
	if (ret) {
		dev_err(system->dev, "Failed to enable regulator: %d", ret);
		return ret;
	}

	return 0;
}

static int panthor_system_regulator_suspend(struct panthor_system *system)
{
	int ret;

	if (!system->regulator)
		return 0;

	ret = regulator_disable(system->regulator);
	if (ret) {
		dev_err(system->dev, "Failed to disable regulator: %d", ret);
		return ret;
	}

	return 0;
}

static struct clk *panthor_system_clk_init(struct device *dev)
{
	struct clk *clk;

	clk = devm_clk_get(dev, NULL);
	if (IS_ERR(clk))
		return clk;

	return clk;
}

static int panthor_system_clk_resume(struct panthor_system *system)
{
	int ret;

	ret = clk_prepare_enable(system->clk);
	if (ret) {
		dev_err(system->dev, "Failed to enable clk: %d", ret);
		return ret;
	}

	return 0;
}

static void panthor_system_clk_suspend(struct panthor_system *system)
{
	clk_disable_unprepare(system->clk);
}

static void l2c_slice_hash_get(struct panthor_system *system, u32 base_addr,
			       union panthor_l2c_slice_hash *u)
{
	for (int si = 0; si < L2C_SLICE_HASH_COUNT; si++)
		u->v15[si] = gpu_read(system->iomem, base_addr + L2C_SLICE_HASH(si));
}

static void l2c_slice_hash_set(struct panthor_system *system, u32 base_addr,
			       union panthor_l2c_slice_hash *u)
{
	for (int si = 0; si < L2C_SLICE_HASH_COUNT; si++)
		gpu_write(system->iomem, base_addr + L2C_SLICE_HASH(si), u->v15[si]);
}

static int l2c_slice_hash_dtb_get(struct panthor_system *system,
				  const char *propname, int offset, int i,
				  union panthor_l2c_slice_hash *u)
{
	return of_property_read_u32_index(system->dev->of_node, propname,
					  offset + i, &u->v15[i]);
}

static int panthor_system_device_tree_coherency_init(struct panthor_system *system, int idx)
{
	struct panthor_system_dt_config *cfg = &system->configs[idx];
	const char *propname = "write-no-snoop-full-transaction";
	char *regname = "SHAREABLE_CACHE_SUPPORT";
	bool write_no_snoop_full_present = true;
	bool write_no_snoop_full_enabled = false;
	bool coherent = false;
	u32 amba_enable;
	u32 val = 0;
	int ret;

	/* Get already defined values */
	amba_enable = gpu_read(system->iomem, cfg->base_addr + AMBA_ENABLE);
	cfg->coherency_protocol = AMBA_COHERENCY_PROTOCOL_GET(amba_enable);
	cfg->write_no_snoop_full_transaction = !!(amba_enable & AMBA_SHAREABLE_CACHE_SUPPORT);

	/* Check if dma-coherent is set */
	coherent = of_dma_is_coherent(system->dev->of_node);

	/* Check if write-no-snoop-full-transaction is set */
	ret = of_property_read_u32_index(system->dev->of_node, propname, idx, &val);
	if (ret == -ENODATA) {
		dev_err(system->dev, "%u: Malformed %s (err=%d)", idx, propname, ret);
		return ret;
	}
	/* -EINVAL: property does not exist, -EOVERFLOW: value not defined for rg */
	if (ret == -EINVAL || ret == -EOVERFLOW)
		write_no_snoop_full_present = false;

	write_no_snoop_full_enabled = !!val;

	/* Check against supported coherency features. */
	if (panthor_am_has_multi_partition(&system->props)) {
		u32 amba_features = gpu_read(system->iomem, cfg->base_addr + AM_AMBA_FEATURES);

		if ((amba_features & AMBA_FEATURES_ACE_LITE) == 0) {
			if (coherent) {
				dev_warn(system->dev,
					"Device does not support ACE_LITE coherency from dtb");
				return -EINVAL;
			}
		}

		if ((amba_features & AMBA_SHAREABLE_CACHE_SUPPORT) == 0) {
			if (write_no_snoop_full_enabled) {
				dev_warn(system->dev,
					 "Device does not support %s from dtb", propname);
				return -EINVAL;
			}
		}
	}
	if (coherent) {
		dev_info(system->dev,
			 "%u: Setting AMBA_ENABLE.COHERENCY_PROTOCOL to ACE_LITE",
			 idx);
		cfg->coherency_protocol = AMBA_COHERENCY_ACE_LITE;
	}

	if (write_no_snoop_full_present) {
		dev_info(system->dev, "%u: Overriding AMBA_ENABLE.%s to %u", idx,
			 regname, write_no_snoop_full_enabled);
		cfg->write_no_snoop_full_transaction = write_no_snoop_full_enabled;
	}

	return 0;
}

static int panthor_system_device_tree_pbha_init(struct panthor_system *system, int idx)
{
	struct panthor_system_dt_config *cfg = &system->configs[idx];
	const char *propname = "pbha-propagate-bits";
	const u32 base_addr = cfg->base_addr;
	u32 l2_config;
	u32 bits;
	int ret;

	l2_config = gpu_read(system->iomem, base_addr + L2_CONFIG);

	cfg->pbha_propagate_bits = L2_CONFIG_PBHA_HWU_GET(l2_config);

	ret = of_property_read_u32_index(system->dev->of_node, propname, idx, &bits);
	if (ret == -ENODATA) {
		dev_err(system->dev, "%u: Malformed %s (err=%d)", idx, propname, ret);
		return ret;
	}
	/* -EINVAL: property does not exist, -EOVERFLOW: value not defined for rg */
	if (ret == -EINVAL || ret == -EOVERFLOW)
		return 0;

	if (!FIELD_FIT(L2_CONFIG_PBHA_HWU_MASK, bits)) {
		dev_err(system->dev, "%u: Invalid propagate-bits: 0x%x", idx, bits);
		return -EINVAL;
	}

	dev_info(system->dev,
			"%u: Overriding L2_CONFIG.PBHA_HWU to 0x%x set from dtb", idx, bits);
	cfg->pbha_propagate_bits = bits;

	return 0;
}

static int panthor_system_device_tree_l2c_slice_hash_init(struct panthor_system *system, int idx)
{
	struct panthor_system_dt_config *cfg = &system->configs[idx];
	char *propname = "l2-hash-values";
	int hash_count = L2C_SLICE_HASH_COUNT;
	int offset = idx * hash_count;
	int len, ret;

	/* disable hash by default */
	cfg->l2c_slice_hash_enable = false;

	if (!of_property_present(system->dev->of_node, propname))
		return 0;

	len = of_property_count_u32_elems(system->dev->of_node, propname);


	if (len < 0 || len % hash_count) {
		dev_err(system->dev, "%u: Malformed %s (len=%d)", idx, propname, len);
		return -EINVAL;
	}

	/* l2-hash-values not defined for this instance, assume not set */
	if (offset >= len)
		return 0;

	for (int i = 0; i < hash_count; i++) {
		ret = l2c_slice_hash_dtb_get(system, propname, offset, i, &cfg->l2c_slice_hash);
		if (ret) {
			dev_err(system->dev, "%u: Malformed %s (err=%d)", idx,
				propname, ret);
			return ret;
		}
	}

	/* we are able to read all hash values */
	dev_dbg(system->dev, "%u: l2-hash-values are found in DT", idx);
	cfg->l2c_slice_hash_enable = true;

	return 0;
}

static int panthor_system_device_tree_property_init(struct panthor_system *system)
{
	int ret;

	system->config_count = AM_UNIT_FEATURES_RESOURCE_GROUPS(system->props.am_unit_features);
	system->configs = devm_kcalloc(system->dev, system->config_count,
				       sizeof(struct panthor_system_dt_config),
				       GFP_KERNEL);
	if (!system->configs)
		return -ENOMEM;

	for (int i = 0; i < system->config_count; i++) {
		struct panthor_system_dt_config *cfg = &system->configs[i];

		if (panthor_am_has_multi_partition(&system->props))
			cfg->base_addr = RG_CONFIG_BASE + (i * RG_CONFIG_STRIDE);
		ret = panthor_system_device_tree_coherency_init(system, i);
		if (ret)
			return ret;

		ret = panthor_system_device_tree_pbha_init(system, i);
		if (ret)
			return ret;

		ret = panthor_system_device_tree_l2c_slice_hash_init(system, i);
		if (ret)
			return ret;
	}

	return 0;
}

static int panthor_system_coherency_set(struct panthor_system *system,
					struct panthor_system_dt_config *cfg)
{
	u32 val;
	u32 new_val;

	val = gpu_read(system->iomem, cfg->base_addr + AMBA_ENABLE);

	new_val = AMBA_COHERENCY_PROTOCOL_SET(cfg->coherency_protocol);
	if (cfg->write_no_snoop_full_transaction)
		new_val |= AMBA_SHAREABLE_CACHE_SUPPORT;

	if (val == new_val)
		return 0;

	gpu_write(system->iomem, cfg->base_addr + AMBA_ENABLE, new_val);

	/* read back and check */
	val = gpu_read(system->iomem, cfg->base_addr + AMBA_ENABLE);
	if (val != new_val) {
		dev_err(system->dev,
			"Device does not support amba configuration 0x%x != 0x%x",
			val, new_val);
		return -EINVAL;
	}

	return 0;
}

static int panthor_system_pbha_set(struct panthor_system *system,
				   struct panthor_system_dt_config *cfg)
{
	u32 val;
	u32 new_val;

	val = gpu_read(system->iomem, cfg->base_addr + L2_CONFIG);

	new_val = val & ~L2_CONFIG_PBHA_HWU_MASK;
	new_val |= L2_CONFIG_PBHA_HWU_SET(cfg->pbha_propagate_bits);

	if (val == new_val)
		return 0;

	gpu_write(system->iomem, cfg->base_addr + L2_CONFIG, new_val);
	dev_dbg(system->dev, "pbha-propagate-bits is set to %u",
		cfg->pbha_propagate_bits);

	return 0;
}

static int panthor_system_l2c_slice_hash_set(struct panthor_system *system,
					     struct panthor_system_dt_config *cfg)
{
	u32 val;
	u32 new_val;

	l2c_slice_hash_set(system, cfg->base_addr, &cfg->l2c_slice_hash);

	val = gpu_read(system->iomem, cfg->base_addr + L2_CONFIG);

	new_val = val & ~L2C_SLICE_HASH_ENABLE;
	if (cfg->l2c_slice_hash_enable)
		new_val |= L2C_SLICE_HASH_ENABLE;

	gpu_write(system->iomem, cfg->base_addr + L2_CONFIG, new_val);

	return 0;
}

static int panthor_system_shader_config_set(struct panthor_system *system,
					     struct panthor_system_dt_config *cfg)
{
	u64 shader_config_lo = gpu_read(system->iomem, cfg->base_addr + SHADER_CONFIG);

	/* PANTHOR_HW_ISSUE_4112260 */
	shader_config_lo |= SHADER_CONFIG_DISABLE_CRC_AFBC_COMPRESSED;
	gpu_write(system->iomem, cfg->base_addr + SHADER_CONFIG, shader_config_lo);

	return 0;
}

/**
 * panthor_system_hw_init() - Initialize System HW.
 * @system: Pointer to a system struct.
 *
 * Initialize System HW registers from device-tree.
 *
 * Return: 0 if success, negative error code otherwise.
 */
static int panthor_system_hw_init(struct panthor_system *system)
{
	for (int i = 0; i < system->config_count; i++) {
		struct panthor_system_dt_config *cfg = &system->configs[i];
		int ret;

		ret = panthor_system_coherency_set(system, cfg);
		if (ret)
			return ret;

		ret = panthor_system_pbha_set(system, cfg);
		if (ret)
			return ret;

		ret = panthor_system_l2c_slice_hash_set(system, cfg);
		if (ret)
			return ret;

		ret = panthor_system_shader_config_set(system, cfg);
		if (ret)
			return ret;
	}

	return 0;
}

static int __system_reset(struct panthor_system *system, u32 reset_cmd)
{
	u32 val;

	trace_panthor_system_am_system_reset(system->dev, reset_cmd);
	gpu_write(system->iomem, AM_SYSTEM_COMMAND, reset_cmd);

	return read_poll_timeout_atomic(gpu_read, val, (val & AM_IRQ_RESET_COMPLETED),
					REG_POLL_SLEEP_US, AM_RESET_TIMEOUT_US, false,
					system->iomem, AM_IRQ_RAWSTAT);
}

static int system_reset(struct panthor_system *system, u32 irq_mask)
{
	int ret;

	panthor_system_irq_disable_events(system, AM_IRQ_DEFAULT_MASK);

	/* Clear RESET_COMPLETED bit before starting system reset. */
	if (gpu_read64(system->iomem, AM_IRQ_RAWSTAT) & AM_IRQ_RESET_COMPLETED)
		panthor_system_irq_clear(system, AM_IRQ_RESET_COMPLETED);

	ret = __system_reset(system, CMD_SOFT_RESET);
	if (ret) {
		dev_err(system->dev, "Failed system soft reset, attempting hard reset");

		ret = __system_reset(system, CMD_HARD_RESET);
		if (ret) {
			dev_err(system->dev, "Failed system hard reset");
			ret = -EIO;
			goto out;
		}
	}

	panthor_system_irq_clear(system, AM_IRQ_RESET_COMPLETED);

	ret = panthor_system_hw_init(system);
	if (ret)
		goto out;

	panthor_assign_hw_init(system->assign);

out:
	panthor_system_irq_enable_events(system, irq_mask);

	return ret;
}

static void panthor_system_regs_save(struct panthor_system *system)
{
	struct panthor_system_regs *regs = &system->regs;
	u32 base_addr = 0;

	gpu_read128(system->iomem, AM_CONFIG, regs->am_config);

	for (int i = 0; i < regs->config_reg_count; i++) {
		struct panthor_system_config_regs *cfg = &regs->config_regs[i];

		if (panthor_am_has_multi_partition(&system->props))
			base_addr = RG_CONFIG_BASE + (i * RG_CONFIG_STRIDE);
		cfg->amba_enable = gpu_read(system->iomem, base_addr + AMBA_ENABLE);
		cfg->l2_config = gpu_read(system->iomem, base_addr + L2_CONFIG);

		gpu_read128(system->iomem, base_addr + CSF_CONFIG, cfg->csf_config);
		gpu_read128(system->iomem, base_addr + SHADER_CONFIG, cfg->shader_config);
		gpu_read128(system->iomem, base_addr + TILER_CONFIG, cfg->tiler_config);
		gpu_read128(system->iomem, base_addr + L2_MMU_CONFIG, cfg->l2_mmu_config);
		gpu_read128(system->iomem, base_addr + NEURAL_CONFIG, cfg->neural_config);

		l2c_slice_hash_get(system, base_addr, &cfg->l2c_slice_hash);
	}
}

static void panthor_system_regs_restore(struct panthor_system *system)
{
	struct panthor_system_regs *regs = &system->regs;
	u32 base_addr = 0;

	gpu_write128(system->iomem, AM_CONFIG, regs->am_config);

	for (int i = 0; i < regs->config_reg_count; i++) {
		struct panthor_system_config_regs *cfg = &regs->config_regs[i];

		if (panthor_am_has_multi_partition(&system->props))
			base_addr = RG_CONFIG_BASE + (i * RG_CONFIG_STRIDE);
		gpu_write(system->iomem, base_addr + AMBA_ENABLE, cfg->amba_enable);
		gpu_write(system->iomem, base_addr + L2_CONFIG, cfg->l2_config);

		gpu_write128(system->iomem, base_addr + CSF_CONFIG, cfg->csf_config);
		gpu_write128(system->iomem, base_addr + TILER_CONFIG, cfg->tiler_config);
		gpu_write128(system->iomem, base_addr + SHADER_CONFIG, cfg->shader_config);
		gpu_write128(system->iomem, base_addr + L2_MMU_CONFIG, cfg->l2_mmu_config);
		gpu_write128(system->iomem, base_addr + NEURAL_CONFIG, cfg->neural_config);

		l2c_slice_hash_set(system, base_addr, &cfg->l2c_slice_hash);
	}
}

static int panthor_system_regs_init(struct panthor_system *system)
{
	struct panthor_system_regs *regs = &system->regs;

	regs->config_reg_count = AM_UNIT_FEATURES_PARTITIONS(system->props.am_unit_features);
	regs->config_regs = devm_kcalloc(
		system->dev, regs->config_reg_count,
		sizeof(struct panthor_system_config_regs), GFP_KERNEL);
	if (!regs->config_regs)
		return -ENOMEM;

	return 0;
}

static int panthor_system_resume(struct device *dev)
{
	struct panthor_system *system = dev_get_drvdata(dev);
	int ret = 0;

	if (!system) {
		dev_err(dev, "Invalid system drvdata");
		return -EINVAL;
	}

	guard(trace_panthor_system_pm_resume)(dev);

	ret = panthor_system_regulator_resume(system);
	if (ret)
		return ret;

	ret = panthor_system_clk_resume(system);
	if (ret)
		goto err_regulator_suspend;

	if (!atomic_read(&system->initialized))
		return 0;

	panthor_system_regs_restore(system);

	panthor_system_irq_resume(system);

	panthor_assign_regs_restore(system->assign);

	return 0;

err_regulator_suspend:
	panthor_system_regulator_suspend(system);
	return ret;
}

static int panthor_system_suspend(struct device *dev)
{
	struct panthor_system *system = dev_get_drvdata(dev);
	int ret = 0;

	if (!system) {
		dev_err(dev, "Invalid system drvdata");
		return -EINVAL;
	}

	guard(trace_panthor_system_pm_suspend)(dev);

	if (!atomic_read(&system->initialized))
		goto out_clk_suspend;

	panthor_assign_regs_save(system->assign);
	panthor_system_irq_suspend(system);

	panthor_system_regs_save(system);

out_clk_suspend:
	panthor_system_clk_suspend(system);
	ret = panthor_system_regulator_suspend(system);
	if (ret)
		dev_err(dev, "Failed to suspend regulator: %d", ret);

	return ret;
}

static int panthor_system_prepare(struct device *dev)
{
	if (pm_runtime_suspended(dev))
		return 1;

	return 0;
}

static int panthor_system_probe(struct platform_device *pdev)
{
	struct panthor_system *system;
	struct regulator *regulator;
	struct resource *res;
	struct device *dev = &pdev->dev;
	struct clk *clk;
	void __iomem *iomem;
	struct irq_data *irqdata;
	int irq, flags = 0;
	int ret = 0;

	system = devm_kzalloc(dev, sizeof(*system), GFP_KERNEL);
	if (!system)
		return -ENOMEM;
	atomic_set(&system->initialized, 0);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res) {
		dev_err(dev, "Invalid I/O resource");
		return -EINVAL;
	}

	iomem = devm_ioremap(dev, res->start, resource_size(res));
	if (!iomem) {
		dev_err(dev, "Failed to ioremap resource %s", res->name);
		return -ENOMEM;
	}

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	irqdata = irq_get_irq_data(irq);
	if (irqdata)
		flags = irqd_get_trigger_type(irqdata);

	regulator = panthor_system_regulator_init(dev);
	if (IS_ERR(regulator))
		return PTR_ERR(regulator);

	clk = panthor_system_clk_init(dev);
	if (IS_ERR(clk))
		return PTR_ERR(clk);

	system->dev = dev;
	system->iomem = iomem;
	system->irq.num = irq;
	system->irq.flags = flags;
	system->irq.mask = AM_IRQ_DEFAULT_MASK;
	spin_lock_init(&system->irq.mask_lock);
	system->regulator = regulator;
	system->clk = clk;

	dev_set_drvdata(dev, system);

	pm_runtime_enable(dev);

	ret = pm_runtime_resume_and_get(dev);
	if (ret) {
		dev_err(dev, "Failed to resume device: %d", ret);
		goto err_exit_disable;
	}

	ret = panthor_am_discover_init(&system->props, iomem);
	if (ret) {
		dev_err(dev, "Invalid AM_ID for %s @ 0x%llx", res->name, res->start);
		goto err_exit;
	}

	ret = panthor_system_regs_init(system);
	if (ret)
		goto err_exit;

	ret = panthor_system_device_tree_property_init(system);
	if (ret)
		goto err_exit;

	/* Reset & Initialize System HW */
	ret = system_reset(system, 0);
	if (ret)
		goto err_exit;

	ret = devm_request_irq(dev, irq, panthor_system_irq_raw_handler,
			       flags | IRQF_SHARED, dev_name(dev), system);
	if (ret) {
		dev_err(dev, "Failed to request interrupt.");
		goto err_exit;
	}
	panthor_system_irq_enable_events(system, AM_IRQ_DEFAULT_MASK);
	panthor_system_irq_resume(system);

	if (panthor_am_has_multi_partition(&system->props)) {
		struct panthor_assign *assign;

		assign = panthor_assign_init(pdev);
		if (IS_ERR(assign)) {
			ret = PTR_ERR(assign);
			dev_err(dev, "Failed to initialize assign subsystem: %pe", assign);
			goto err_exit;
		}
		system->assign = assign;
	}
	dev_info(dev, "probed");
	atomic_set(&system->initialized, 1);

err_exit:
	pm_runtime_put_sync_suspend(dev);
err_exit_disable:
	if (ret)
		pm_runtime_disable(dev);

	return ret;
}

static void panthor_system_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;

	pm_runtime_disable(dev);

	if (pm_runtime_status_suspended(dev))
		return;

	panthor_system_suspend(dev);
	pm_runtime_set_suspended(dev);
}

static const struct dev_pm_ops panthor_system_pm_ops = {
	.prepare = panthor_system_prepare,
	.suspend = panthor_system_suspend,
	.resume = panthor_system_resume,
	.runtime_suspend = panthor_system_suspend,
	.runtime_resume = panthor_system_resume,
};


static const struct of_device_id panthor_system_dt_match[] = {
	{ .compatible = "arm,mali-gen5-am-system" },
	{}
};

static struct platform_driver panthor_system_driver = {
	.probe = panthor_system_probe,
	.remove = panthor_system_remove,
	.driver = {
		.name = "panthor_system",
		.pm = pm_ptr(&panthor_system_pm_ops),
		.of_match_table = panthor_system_dt_match,
	},
};

module_platform_driver(panthor_system_driver);

MODULE_AUTHOR("ARM Ltd.");
MODULE_DESCRIPTION("GPU system driver for AM GPUs");
MODULE_LICENSE("Dual MIT/GPL");
