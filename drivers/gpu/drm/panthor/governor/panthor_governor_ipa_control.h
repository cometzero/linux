/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_IPA_CONTROL_H_
#define _PANTHOR_GOVERNOR_IPA_CONTROL_H_

#include <linux/math64.h>
#include <linux/types.h>

struct devfreq_dev_status;
struct panthor_governor_ipa_client;

/*
 * Status flags from the STATUS register of the IPA Control interface.
 */

/** define STATUS_COMMAND_ACTIVE - Externally triggered command active */
#define STATUS_COMMAND_ACTIVE BIT(0)
/** define STATUS_TIMER_ACTIVE - Timer-triggered command active */
#define STATUS_TIMER_ACTIVE BIT(1)
/** define STATUS_AUTO_ACTIVE - Auto-triggered command active */
#define STATUS_AUTO_ACTIVE BIT(2)
/** define STATUS_PROTECTED_MODE - GPU is or has been in protected mode */
#define STATUS_PROTECTED_MODE BIT(8)
/** define STATUS_RESET - GPU has been reset */
#define STATUS_RESET BIT(9)
/** define STATUS_TIMER_ENABLED - Timer enabled */
#define STATUS_TIMER_ENABLED BIT(31)

/**
 * enum ipa_block_type - Type of counter block for performance counters
 *
 * @IPA_BLOCK_TYPE_CSHW:   CS Hardware counters.
 * @IPA_BLOCK_TYPE_MEMSYS: Memory System counters.
 * @IPA_BLOCK_TYPE_TILER:  Tiler counters.
 * @IPA_BLOCK_TYPE_SHADER: Shader Core counters.
 * @IPA_BLOCK_TYPE_NEURAL: Neural Accelerator counters.
 * @IPA_BLOCK_TYPE_NUM:    Number of core types.
 */
enum ipa_block_type {
	IPA_BLOCK_TYPE_CSHW = 0,
	IPA_BLOCK_TYPE_MEMSYS,
	IPA_BLOCK_TYPE_TILER,
	IPA_BLOCK_TYPE_SHADER,
	IPA_BLOCK_TYPE_NEURAL,

	/* Must be the last in the enum */
	IPA_BLOCK_TYPE_NUM
};

/**
 * enum ipa_control_command_type -  Supported IPA_CONTROL commands
 *
 * @COMMAND_NOP: No operation.
 * @COMMAND_APPLY: Apply counter selections and configurations.
 *                 This broadcasts counter configurations to all
 *                 powered-up cores and also clears the counters in
 *                 these cores.
 *                 This does not affect the VALUE registers.
 * @COMMAND_CLEAR: Clear all VALUE registers to zero.
 *                 This does not affect the counters in the
 *                 individual cores.
 * @COMMAND_SAMPLE: Sample counters in all powered-up cores,
 *                  accumulating into VALUE registers.
 *                  The counters in each core are cleared to
 *                  zero after the sampling is complete
 * @COMMAND_PROTECTED_ACK: Acknowledge that the GPU has been in
 *                         protected mode and clear the protected_mode
 *                         status bit.
 * @COMMAND_RESET_ACK: Acknowledge that the GPU has done a soft or
 *                     hard reset, and clear the reset status bit.
 * @COMMAND_RESERVED: Reserved command.
 */
enum ipa_control_command_type {
	COMMAND_NOP,
	COMMAND_APPLY,
	COMMAND_CLEAR,
	COMMAND_SAMPLE,
	COMMAND_PROTECTED_ACK,
	COMMAND_RESET_ACK,
	COMMAND_RESERVED
};

/**
 * define IPA_SAMPLING_COUNT - Number of counter samples per devfreq polling
 *                             interval.
 *
 * By default, this results in an automatic sample every 10 ms, which strikes a
 * good balance between recency of counters (and thus accuracy of the utilization
 * calculation) and overhead of sampling.
 */
#define IPA_SAMPLING_COUNT 10

/**
 * IPA_SAMPLING_FREQ_MS - Calculate the interval between counter samples, used
 *                        for setting the TIMER control
 *
 * @sampling_ms: devfreq polling interval.
 *
 * Return: Number of milliseconds between samples, used to program the TIMER
 *         register.
 */
#define IPA_SAMPLING_FREQ_MS(sampling_ms) (div_u64(sampling_ms, IPA_SAMPLING_COUNT))

/**
 * panthor_governor_ipa_control_utilization() - Get GPU utilization
 *
 * @client: Pointer to the IPA client.
 * @devfreq_status: Output structure containing the GPU utilization following
 *                  DevFreq status format.
 *
 * Return: 0 on success. Error code otherwise
 */
int __must_check panthor_governor_ipa_control_utilization(
	struct panthor_governor_ipa_client *client, struct devfreq_dev_status *devfreq_status);

/**
 * panthor_governor_ipa_control_init() - Initialize IPA controle private data
 *
 * @client: Pointer to the IPA client.
 * @current_frequency: Current GPU frequency used for sampling utilization.
 *
 * Return: Pointer to IPA_CONTROL struct on success, error cast to pointer type
 *         on failure.
 */
int __must_check panthor_governor_ipa_control_init(struct panthor_governor_ipa_client *client,
						    unsigned long current_frequency);

/**
 * panthor_governor_ipa_control_term() - Terminate IPA controle private data
 *
 * @client: Pointer to the IPA client.
 */
void panthor_governor_ipa_control_term(struct panthor_governor_ipa_client *client);

/**
 * panthor_governor_ipa_control_get_value - Read a counter from the IPA client internal
 *                                           buffer.
 * @client: Pointer to the IPA client.
 * @type: The type of the hardware block this counter corresponds to.
 * @counter_off: The offset of the requested counter in the block of type @type.
 *
 * This function returns a single counter from the IPA client internal buffer that was populated
 * during the last read from hardware. Note that this function will not request a direct hardware
 * read and it is the caller's responsibility to do so to ensure up-to-date counter values.
 *
 * Return: value of the counter from the internal buffer.
 */
u64 panthor_governor_ipa_control_get_value(struct panthor_governor_ipa_client *client,
					    enum ipa_block_type type, u8 counter_off);

/**
 * panthor_governor_ipa_control_counter_enabled - Check if a counter is enabled at
 *                                                 IPA_CONTROL interface.
 *
 * @client: Pointer to the IPA client.
 * @type: The type of the hardware block this counter corresponds to.
 * @counter_off: The offset of the requested counter in the block of type @type.
 *
 * Return: true if the counter is enabled, false otherwise.
 */
bool __must_check panthor_governor_ipa_control_counter_enabled(
	struct panthor_governor_ipa_client *client, enum ipa_block_type type, u8 counter_off);

/**
 * panthor_governor_ipa_control_counters_init - Request a counter from the IPA_CONTROL interface.
 *                                       calculations.
 * @client: Pointer to the IPA client.
 * @type: The type of the hardware block this counter corresponds to.
 * @counter_off: The offset of the requested counter in the block of type @type.
 *
 * This function tracks a single counter that will be requested via the IPA_CONTROL interface
 * when the IPA_CONTROL backend is started.
 *
 * Note that the following restrictions apply on the counters that can be requested:
 * - counters from the third counter set  cannot be requested.
 * - header counters cannot be requested for any block type.
 *
 * Return: 0 on success, error code otherwise.
 */
int __must_check panthor_governor_ipa_control_counters_init(
	struct panthor_governor_ipa_client *client, enum ipa_block_type type, u8 counter_off);

/**
 * panthor_governor_ipa_control_start - Start the IPA_CONTROL sampling and utilization
 *                                       calculations.
 * @client: Pointer to the IPA client.
 * @current_frequency: Frequency that the GPU is operating at when sampling starts.
 *
 * This function programs the hardware with the counters requested by the caller of
 * the interface via @panthor_governor_ipa_control_counters_init and starts the
 * timer for subsampling.
 *
 * Return: 0 on success, error code otherwise.
 */
int __must_check panthor_governor_ipa_control_start(struct panthor_governor_ipa_client *client,
						     unsigned long current_frequency);

/**
 * panthor_governor_ipa_control_stop - Stop the IPA_CONTROL sampling and utilization
 *                                       calculations.
 * @client: Pointer to the IPA client.
 *
 * This function undoes the register interface programming done in
 * @panthor_governor_ipa_control_start in the following order:
 * 1. It zeroes the TIMER register
 * 2. It issues a COMMAND_CLEAR to clear the values in the VALUE_n registers.
 * 3. It sets all of the SELECT_n registers to zero.
 *
 * Return: 0 on success, error code otherwise.
 */
int __must_check panthor_governor_ipa_control_stop(struct panthor_governor_ipa_client *client);

/**
 * panthor_governor_ipa_control_get_values - Read configured IPA_CONTROL register values from
 *                                            the hardware.
 * @client: Pointer to the IPA client.
 *
 * This function will read the latest values from the VALUE_n register arrays into an
 * internal buffer. Note that this function will trigger a manual sample before reading registers.
 */
void panthor_governor_ipa_control_get_values(struct panthor_governor_ipa_client *client);

/**
 * panthor_governor_ipa_control_status_condition() - Condition check for the given IPA Control
 *                                                    status flags
 *
 * @client: Pointer to the IPA client.
 * @flags: Flags for checking.
 * @wait_active: Checking for any active when true, otherwise (false) for non-active.
 * @status: The last value read from IPA control status register.
 *
 * Return: 0 on condition satisfied, otherwise -ETIMEDOUT, marking the check timed-out.
 */
int __must_check panthor_governor_ipa_control_status_condition(
	struct panthor_governor_ipa_client *client, u32 flags, bool wait_active, u32 *status);

#endif /* _PANTHOR_GOVERNOR_IPA_CONTROL_H_ */
