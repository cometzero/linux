// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2024 ARM Limited. All rights reserved. */

#include "panthor_governor_hw_access.h"
#include "panthor_governor_ipa.h"
#include "panthor_governor_ipa_control.h"
#include "panthor_governor_trace.h"

#include <linux/bitmap.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/devfreq.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>

#define IPA_REGISTER_OFFSET(type, idx) (type * GOV_IPA_CONTROL_NUM_BLOCK_COUNTERS + idx)

/**
 * struct panthor_governor_ipa_control - Panthor IPA control external interface.
 *
 * @nr_counters: Number of counters enabled in the interface.
 * @enabled_counters: Per-counter metadata to allow reconstructing a counter's
 *                    offset into the register array
 * @selects: Array of the selected blocks on the IPA control register page.
 * @values: Sample holding raw counter values for reference.
 * @aw_switch_value: Sample holding VALUE_AW_SWITCH counter value.
 * @prev_aw_switch_value: Previous @aw_switch_value.
 * @start_time: Time at the start of sampling.
 */
struct panthor_governor_ipa_control {
	size_t nr_counters;
	struct panthor_governor_enabled_counters {
		enum ipa_block_type type;
		u8 counter_off;
		u8 idx;
	} enabled_counters[GOV_IPA_CONTROL_MAX_COUNTERS];

	u64 selects[IPA_BLOCK_TYPE_NUM];
	u64 values[GOV_IPA_CONTROL_MAX_COUNTERS];
	u64 aw_switch_value;
	u64 prev_aw_switch_value;
	ktime_t start_time;
};

#ifdef CONFIG_DRM_PANTHOR_IPA_COMMAND_TIMEOUT_US
#define PANTHOR_GOVERNOR_IPA_COMMAND_TIMEOUT_US CONFIG_DRM_PANTHOR_IPA_COMMAND_TIMEOUT_US
#else
#define PANTHOR_GOVERNOR_IPA_COMMAND_TIMEOUT_US 10000
#endif

int __must_check panthor_governor_ipa_control_status_condition(
	struct panthor_governor_ipa_client *client, u32 flags, bool wait_active, u32 *status)
{
	const unsigned long polling_duration_us = PANTHOR_GOVERNOR_IPA_COMMAND_TIMEOUT_US;
	const unsigned long polling_interval_us = polling_duration_us / 10;
	int ret = readl_relaxed_poll_timeout_atomic(client->reg + GOV_IPA_CONTROL_STATUS,
						    *status,
						    wait_active ?
						    (*status & flags) : !(*status & flags),
						    polling_interval_us, polling_duration_us);

	if (ret == -ETIMEDOUT)
		dev_warn(client->dev,
			 "Timeout for IPA_CONTROL.STATUS(cond: 0x%x val: 0x%x). HW may be stuck",
			 wait_active ? (*status & flags) : !(*status & flags), *status);

	return ret;
}

/**
 * panthor_governor_ipa_control_command() - Issue a IPA_CONTROL command
 *
 * @client: Pointer to the IPA client.
 * @cmd: IPA_CONTROL command to issue.
 *
 * This function waits for the GPU to be ready before issue a command.
 * After issuing it waits for the command to complete. Times out otherwise.
 *
 * COMMAND_CLEAR, COMMAND_RESET_ACK and COMMAND_PROTECTED_ACK will be issued
 * only if command_active flag is low. Manual COMMAND_APPLY and COMMAND_SAMPLE
 * will be issued only if command_active and timer_active flags are low.
 * auto_active flag is set only when automatic COMMAND_APPLY and COMMAND_SAMPLE
 * are issued by AM. This flag won't affect manual commands.
 *
 * Return: 0 on success. Error code otherwise
 */
static int __must_check panthor_governor_ipa_control_command(
	struct panthor_governor_ipa_client *client, enum ipa_control_command_type cmd)
{
	u32 flags, status;

	compiletime_assert(COMMAND_RESERVED <= U8_MAX, "Invalid IPA_CONTROL common type size");

	switch (cmd) {
	case COMMAND_CLEAR:
	case COMMAND_RESET_ACK:
	case COMMAND_PROTECTED_ACK:
		flags = STATUS_COMMAND_ACTIVE;
		break;
	case COMMAND_APPLY:
	case COMMAND_SAMPLE:
		flags = STATUS_COMMAND_ACTIVE | STATUS_TIMER_ACTIVE;
		break;
	case COMMAND_NOP:
		flags = 0;
		break;
	default:
		dev_err(client->dev, "Invalid IPA_CONTROL command: %u", cmd);
		return -EINVAL;
	}

	if (panthor_governor_ipa_control_status_condition(client, flags, false, &status)) {
		dev_err(client->dev, "IPA_CONTROL command: %u not issued due to STATUS: %x",
			cmd, status);
		return -EINVAL;
	}

	writel(cmd, client->reg + GOV_IPA_CONTROL_COMMAND);

	if (panthor_governor_ipa_control_status_condition(client, flags, false, &status)) {
		dev_err(client->dev, "IPA_CONTROL command: %u hasn't completed, STATUS: %x",
			 cmd, status);
		return -EINVAL;
	}

	return 0;
}

static void panthor_governor_ipa_control_selects(struct panthor_governor_ipa_client *client)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;
	int i;

	for (i = 0; i < IPA_BLOCK_TYPE_NUM; i++) {
		const u64 selects = ipa_control->selects[i];

		gpu_writeq(selects, client->reg + GOV_IPA_SELECT_BLOCK_OFFSET(i));
	}
}

static void initialize_aw_switch(struct panthor_governor_ipa_client *client)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;

	ipa_control->aw_switch_value = gpu_readq(client->reg + GOV_IPA_CONTROL_VALUE_AW_SWITCH);
	ipa_control->prev_aw_switch_value = ipa_control->aw_switch_value;
}

static void panthor_governor_ipa_control_reset_values(struct panthor_governor_ipa_client *client)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;
	int i;

	for (i = 0; i < GOV_IPA_CONTROL_MAX_COUNTERS; i++)
		ipa_control->values[i] = 0;

	initialize_aw_switch(client);
}

void panthor_governor_ipa_control_get_values(struct panthor_governor_ipa_client *client)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;
	int i;

	if (panthor_governor_ipa_control_command(client, COMMAND_SAMPLE)) {
		dev_err(client->dev, "Failed to issue SAMPLE command");
		return;
	}

	for (i = 0; i < IPA_BLOCK_TYPE_NUM; i++) {
		DECLARE_BITMAP(selects, BITS_PER_TYPE(u64));
		unsigned long unused_clump;
		unsigned int idx = 0;

		bitmap_from_u64(selects, ipa_control->selects[i]);

		for_each_set_clump8(idx, unused_clump, selects, BITS_PER_TYPE(u64)) {
			const u64 offset = div_u64(idx, 8);
			const u64 ctr_value =
				gpu_readq(client->reg + GOV_IPA_VALUE_OFFSET(i, offset));
			u64 *const ctr_pos = &ipa_control->values[IPA_REGISTER_OFFSET(i, offset)];

			*ctr_pos = ctr_value;

			(void)selects;
		}
	}

	ipa_control->aw_switch_value = gpu_readq(client->reg + GOV_IPA_CONTROL_VALUE_AW_SWITCH);
}

/*
 * panthor_governor_ipa_control_store_aw_switch() - Store VALUE_AW_SWITCH counter value
 *
 * @client: Pointer to the IPA client.
 *
 * After CLEAR command is issued the counter value is stored to calculate the increased value
 * on the next DevFreq polling.
 */
static void panthor_governor_ipa_control_store_aw_switch(struct panthor_governor_ipa_client *
							  client)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;

	ipa_control->prev_aw_switch_value = gpu_readq(client->reg +
						      GOV_IPA_CONTROL_VALUE_AW_SWITCH);
}

/*
 * panthor_governor_ipa_control_get_aw_switch() - Get VALUE_AW_SWITCH counter value
 *
 * @client: Pointer to the IPA client.
 *
 * Return: The increased VALUE_AW_SWITCH counter value against previous one.
 *         0 on error.
 */
static u64 panthor_governor_ipa_control_get_aw_switch(struct panthor_governor_ipa_client *client)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;
	u64 d;

	/*
	 * System or PIN reset will initialize VALUE_AW_SWITCH counter
	 * which would make the subtraction (aw_switch_value - prev_aw_switch_value)
	 * invalid. Initialize prev_aw_switch_value in this case.
	 */
	if (check_sub_overflow(ipa_control->aw_switch_value,
			       ipa_control->prev_aw_switch_value, &d)) {
		dev_dbg(client->dev, "aw_switch counter reset detected, reinitializing");
		initialize_aw_switch(client);

		return 0;
	}

	return ipa_control->aw_switch_value - ipa_control->prev_aw_switch_value;
}

/**
 * find_next_empty_clump8 - find next 8-bit clump with unset bits in a memory region
 *
 * @addr: address to base the search on
 * @size: bitmap size in number of bits
 * @offset: bit offset at which to start searching.
 *
 * Return: offset to the next empty clump if one exists, otherwise the @size
 */
static unsigned long find_next_empty_clump8(const unsigned long *addr, unsigned long size,
					    unsigned long offset)
{
	unsigned long clump;

	do {
		offset = find_next_zero_bit(addr, size, offset);
		if (offset == size)
			return size;

		offset = round_down(offset, 8);

		clump = bitmap_get_value8(addr, offset);

		if (clump)
			offset += 8;
	} while (clump);

	return offset;
}

bool __must_check panthor_governor_ipa_control_counter_enabled(
	struct panthor_governor_ipa_client *client, enum ipa_block_type type, u8 counter_off)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;
	size_t i;

	for (i = 0; i < ipa_control->nr_counters; i++) {
		struct panthor_governor_enabled_counters *ctr = &ipa_control->enabled_counters[i];

		if ((ctr->type == type) && (ctr->counter_off == counter_off))
			return true;
	}

	return false;
}

int __must_check panthor_governor_ipa_control_counters_init(
	struct panthor_governor_ipa_client *client, enum ipa_block_type type, u8 counter_off)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;
	DECLARE_BITMAP(selects, BITS_PER_TYPE(u64));
	const int bits = BITS_PER_TYPE(u64);
	int offset;

	if (IS_ERR_OR_NULL(ipa_control))
		return -EINVAL;

	if (type < IPA_BLOCK_TYPE_CSHW)
		return -EINVAL;

	if (type >= IPA_BLOCK_TYPE_NUM)
		return -EINVAL;

	if (panthor_governor_ipa_control_counter_enabled(client, type, counter_off))
		return -EINVAL;

	bitmap_from_u64(selects, ipa_control->selects[type]);
	offset = find_next_empty_clump8(selects, bits, 0);

	if (counter_off >= U8_MAX) {
		dev_err(client->dev, "Cannot request a counter in the third counter set");
		return -EINVAL;
	}

	if (offset == bits) {
		dev_err(client->dev, "Cannot request more than %zu IPA counters per block type",
			GOV_IPA_CONTROL_NUM_BLOCK_COUNTERS);
		return -EINVAL;
	}

	ipa_control->selects[type] |= ((u64)counter_off << offset);
	ipa_control->enabled_counters[ipa_control->nr_counters++] =
		(struct panthor_governor_enabled_counters){ .type = type,
							     .counter_off = counter_off,
							     .idx = div_u64(offset, 8) };

	return 0;
}

u64 panthor_governor_ipa_control_get_value(struct panthor_governor_ipa_client *client,
					    enum ipa_block_type type, u8 counter_off)
{
	struct panthor_governor_ipa_control *ipa_control = client->private_data;
	u8 idx = U8_MAX;
	size_t i;

	for (i = 0; i < ipa_control->nr_counters; i++) {
		struct panthor_governor_enabled_counters *ctr = &ipa_control->enabled_counters[i];

		if ((ctr->type == type) && (ctr->counter_off == counter_off))
			idx = ctr->idx;
	}

	if (idx >= U8_MAX) {
		dev_info(client->dev, "Requesting unknown counter %u from type %d", counter_off,
			 type);

		return 0;
	}

	return ipa_control->values[IPA_REGISTER_OFFSET(type, idx)];
}

static int panthor_governor_ipa_control_status_ack(struct panthor_governor_ipa_client *client,
						    u32 status)
{
	/* Acknowledge handling of STATUS_PROTECTED_MODE and STATUS_RESET */
	if (status & STATUS_PROTECTED_MODE) {
		int ret = panthor_governor_ipa_control_command(client, COMMAND_PROTECTED_ACK);

		if (ret) {
			dev_err(client->dev, "Failed to issue PROTECTED_ACK command");
			return ret;
		}
	}

	if (status & STATUS_RESET) {
		int ret = panthor_governor_ipa_control_command(client, COMMAND_RESET_ACK);

		if (ret) {
			dev_err(client->dev, "Failed to issue RESET_ACK command");
			return ret;
		}
	}

	return 0;
}

static int panthor_governor_ipa_control_config_counters(struct panthor_governor_ipa_client *client)
{
	int ret;

	panthor_governor_ipa_control_selects(client);

	ret = panthor_governor_ipa_control_command(client, COMMAND_APPLY);
	if (ret) {
		dev_err(client->dev, "Failed to select and apply IPA_CONTROL counters");
		return ret;
	}

	ret = panthor_governor_ipa_control_command(client, COMMAND_CLEAR);
	if (ret) {
		dev_err(client->dev, "Failed to clear counter values");
		return ret;
	}

	panthor_governor_ipa_control_reset_values(client);

	return ret;
}

int __must_check panthor_governor_ipa_control_utilization(
	struct panthor_governor_ipa_client *client, struct devfreq_dev_status *devfreq_status)
{
	struct panthor_governor_ipa_control *ipa_control;
	struct clk *clk;
	u64 gpu_active_cycles = 0;
	u64 aw_switch_cycles = 0;
	unsigned long total_time = 0;
	unsigned long busy_time = 0;
	unsigned long active_time = 0;
	unsigned long aw_switch_time = 0;
	unsigned long gpu_freq;
	u32 ipa_control_status;
	int err = 0;

	if (IS_ERR_OR_NULL(client) || IS_ERR_OR_NULL(devfreq_status))
		return -EINVAL;

	ipa_control = client->private_data;

	if (IS_ERR_OR_NULL(ipa_control))
		return -EINVAL;

	clk = clk_get(client->dev, NULL);

	if (IS_ERR(clk)) {
		err = PTR_ERR(clk);
		dev_err(client->dev, "clk_get failed: %d", err);
		return err;
	}

	gpu_freq = clk_get_rate(clk);
	clk_put(clk);

	/* For system reset, selectors need to be reconfigured. */
	if (!gpu_readq(client->reg + GOV_IPA_CONTROL_SELECT_CSHW)) {
		dev_warn(client->dev, "Reset might have triggered. Reconfig SELECTs");
		err = panthor_governor_ipa_control_config_counters(client);
		if (err)
			return err;
	}

	if (!gpu_freq) {
		dev_err(client->dev, "failed to get gpu_freq");
		return -EINVAL;
	}

	/* Read IPA_CONTROL counters */
	panthor_governor_ipa_control_get_values(client);

	total_time = ktime_sub(ktime_get_ns(), ipa_control->start_time);

	ipa_control_status = readl(client->reg + GOV_IPA_CONTROL_STATUS);

	if (ipa_control_status & STATUS_PROTECTED_MODE) {
		/*
		 * Formula Protected Mode:
		 *
		 * - total_time [nsec] = end_time [nsec] - start_time [nsec]
		 * - busy_time [nsec] = total_time [nsec]
		 *
		 * If the GPU clock is enabled
		 * Assume the GPU is busy over the entire sampling period.
		 */
		busy_time = total_time;
	} else {
		/*
		 * Formula Normal Mode:
		 *
		 * - total_time [nsec] = end_time [nsec] - start_time [nsec]
		 * - busy_time [nsec] = active_time + aw_switch_time
		 * - active_time [nsec] = gpu_active_cycles / gpu_freq [hz] * NSEC_PER_SEC [nsec]
		 * - aw_switch_time [nsec] = aw_switch_cycles / gpu_freq [hz] * NSEC_PER_SEC [nsec]
		 * - gpu_freq [hz] = 1 [cycle] / period [sec]
		 */
		gpu_active_cycles = panthor_governor_ipa_control_get_value(
			client, IPA_BLOCK_TYPE_CSHW, GOV_IPA_CONTROL_GPU_ACTIVE_IDX);
		active_time = mul_u64_u32_div(gpu_active_cycles, NSEC_PER_SEC, gpu_freq);
		aw_switch_cycles = panthor_governor_ipa_control_get_aw_switch(client);
		aw_switch_time = mul_u64_u32_div(aw_switch_cycles, NSEC_PER_SEC, gpu_freq);
		busy_time = active_time + aw_switch_time;
	}

	devfreq_status->total_time = total_time;
	devfreq_status->busy_time = busy_time;
	devfreq_status->current_frequency = gpu_freq;

	/* Prepare the next sample */
	ipa_control->start_time = ktime_get_ns();

	err = panthor_governor_ipa_control_status_ack(client, ipa_control_status);
	if (err)
		goto exit;

	err = panthor_governor_ipa_control_command(client, COMMAND_CLEAR);
	if (err)
		goto exit;

	panthor_governor_ipa_control_store_aw_switch(client);

	dev_dbg(client->dev, "IPA_CONTROL_STATUS: 0x%x, active_time: %lu ns, aw_switch_time: %lu ns, total_time: %lu ns current_frequency: %lu Hz, utilization(active_time): %llu, utilization(aw_switch_time): %llu, utilization: %llu",
		ipa_control_status, active_time, aw_switch_time, total_time, gpu_freq,
		total_time ? mul_u64_u64_div_u64(active_time, 100, total_time) : 0,
		total_time ? mul_u64_u64_div_u64(aw_switch_time, 100, total_time) : 0,
		total_time ? mul_u64_u64_div_u64(devfreq_status->busy_time, 100, total_time) : 0);

exit:
	return err;
}

int __must_check panthor_governor_ipa_control_init(struct panthor_governor_ipa_client *client,
						    unsigned long current_frequency)
{
	struct panthor_governor_ipa_control *ipa_control;
	int ret;

	if (IS_ERR_OR_NULL(client))
		return -EINVAL;

	ipa_control = devm_kzalloc(client->dev, sizeof(*ipa_control), GFP_KERNEL);

	if (IS_ERR_OR_NULL(ipa_control))
		return -ENOMEM;

	if (!current_frequency)
		return -EINVAL;

	client->private_data = ipa_control;
	ret = panthor_governor_ipa_control_counters_init(client, IPA_BLOCK_TYPE_CSHW,
							 GOV_IPA_CONTROL_GPU_ACTIVE_IDX);
	if (ret)
		client->private_data = NULL;

	return ret;
}

int __must_check panthor_governor_ipa_control_start(struct panthor_governor_ipa_client *client,
						    unsigned long current_frequency)
{
	struct panthor_governor_ipa_control *ipa_control;
	int ret;

	if (IS_ERR_OR_NULL(client))
		return -EINVAL;

	ipa_control = client->private_data;

	if (!ipa_control)
		return 0;

	ret = panthor_governor_ipa_control_config_counters(client);
	if (ret)
		return ret;

	ipa_control->start_time = ktime_get_ns();

	return ret;
}

int __must_check panthor_governor_ipa_control_stop(struct panthor_governor_ipa_client *client)
{
	int err;
	struct panthor_governor_ipa_control *ipa_control;

	if (IS_ERR_OR_NULL(client))
		return -EINVAL;

	ipa_control = client->private_data;

	if (IS_ERR_OR_NULL(ipa_control))
		return -EINVAL;

	err = panthor_governor_ipa_control_command(client, COMMAND_CLEAR);
	if (err) {
		dev_err(client->dev, "Failed to clear counter values");
		return err;
	}

	panthor_governor_ipa_control_reset_values(client);

	return err;
}

void panthor_governor_ipa_control_term(struct panthor_governor_ipa_client *client)
{
	WARN_ON(panthor_governor_ipa_control_stop(client));

	devm_kfree(client->dev, client->private_data);
	client->private_data = NULL;
}
