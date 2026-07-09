/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2024 ARM Limited. All rights reserved. */

#ifndef _PANTHOR_GOVERNOR_IPA_POWER_H_
#define _PANTHOR_GOVERNOR_IPA_POWER_H_

struct panthor_governor_ipa_control;
struct panthor_governor_ipa_client;

/**
 * panthor_governor_ipa_power_model_init - Initialize and start the IPA
 *                                          power model.
 * @client: Pointer to the IPA client.
 *
 * This function reads the devicetree binding configuration and attempts
 * to initialize thermal cooling device using two models:
 * - a thermal model: for low GPU utilization, we fall back to a model using the
 *    thermal zone of the GPU for calculating static and dynamic power draw.
 * - an IPA model: when utilization crosses a user-specified threshold, the
 *    IPA model is used for dynamic and real power calculations.
 *
 *
 * Note that the power model will still be operational even if the required
 * DTB entries are not present for the thermal model or the IPA model, but
 * are disabled when none of the relevant groups are enabled. Additionally,
 * the IPA model cannot function without any regulators registered with the
 * governor.
 *
 * Context: the @client must have a valid instance of the IPA_CONTROL interface
 *  attached to it.
 *
 * Return: 0 on success, -EOPNOTSUPP if neither of the models are supported,
 *  and error code otherwise.
 */
int __must_check
panthor_governor_ipa_power_model_init(struct panthor_governor_ipa_client *client);

/**
 * panthor_governor_ipa_power_model_term - Terminate an existing IPA power model
 *
 * @client: Pointer to the IPA client.
 */
void panthor_governor_ipa_power_model_term(struct panthor_governor_ipa_client *client);

#if IS_ENABLED(CONFIG_DRM_PANTHOR_GOVERNOR_TEST)
struct device;
/**
 * panthor_governor_get_devfreq_cooling_power - Get a pointer to the devfreq cooling
 *                                               power device model.
 *
 * @dev: Parent device pointer.
 *
 * Note that the internal structure of the power model remains unknown, and this
 * is the minimal amount of data needed for tests.
 *
 * Return: pointer to a devfreq cooling power device if one is associated with
 * the device, or NULL otherwise.
 */
struct devfreq_cooling_power *__must_check
panthor_governor_get_devfreq_cooling_power(struct device *dev);

/**
 * panthor_governor_get_thermal_cooling_device - Get a pointer to the thermal cooling device
 *						 register with the power model.
 *
 * @dev: Parent device pointer.
 *
 *
 * Return: pointer to a thermal cooling devce if one is associated with
 * the device, or NULL otherwise.
 */
struct thermal_cooling_device *__must_check
panthor_governor_get_thermal_cooling_device(struct device *dev);
#endif /* CONFIG_DRM_PANTHOR_GOVERNOR_TEST */
#endif /* _PANTHOR_GOVERNOR_IPA_POWER_H_ */
