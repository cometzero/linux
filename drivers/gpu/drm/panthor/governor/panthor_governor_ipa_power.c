// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2024 ARM Limited. All rights reserved. */

#include "panthor_governor_hw_access.h"
#include "panthor_governor_ipa.h"
#include "panthor_governor_ipa_control.h"
#include "panthor_governor_ipa_power.h"
#include "panthor_governor_trace.h"

#include <linux/clk-provider.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/devfreq.h>
#include <linux/devfreq_cooling.h>
#include <linux/device.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <kunit/visibility.h>

/**
 * define MAX_COUNTER_INCREMENT - maximum increment that is expected for a counter value during a
 *  sampling interval is derived assuming:
 *  - max sampling interval of 1 second.
 *  - max GPU frequency of 2 GHz.
 *  - max number of cores as 32.
 *  - max increment of 4 in per core counter value at every clock cycle.
 *
 *  So max increment = 2 * 10^9 * 32 * 4 = ~2^38.
 *  If a counter increases by an amount greater than this value, then an error
 *  will be returned and the simple power model will be used.
 */
#define MAX_COUNTER_INCREMENT (((u64)1 << 38) - 1)

/**
 * define TOP_LEVEL_DYN_COEFF_SCALER - this is used if the dynamic power for toplevel is estimated
 *  separately through the counter model. To roughly match the contribution of top-level power in
 *  the total dynamic power, when calculated through counter model, this scalar is used for the
 *  dynamic coefficient specified in the device tree for simple power model. This value was
 *  provided by the HW team after taking all the power data collected and dividing top level power
 *  by shader core power and then averaging it across all samples.
 */
#define TOP_LEVEL_DYN_COEFF_SCALER (3)

/**
 * enum panthor_ipa_logical_blocks - logical segments in which the IPA calculation takes
 * place. Due to the non-uniform contributions of the individual block types to the power
 * draw, the IPA weights are used in three separate linear combinations to compute the
 * dynamic coefficients.
 *
 * @IPA_LOGICAL_BLOCK_TOPLEVEL: The top-level logical block, consisting of the CSHW,
 *                              the memory system and tiler blocks.
 * @IPA_LOGICAL_BLOCK_SHADER:   The logical block representing the shader cores.
 * @IPA_LOGICAL_BLOCK_NEURAL:   The logical block representing the neural accelerators.
 * @IPA_LOGICAL_BLOCK_NUM:      The number of logical blocks used for the calculation.
 *
 * Note that this division is not strictly physically necessary, but it helps
 * ensure that none of the dynamic coefficients are negative, which in turn
 * reduces the pressure on the limited bit width the calculations admit.
 */
enum panthor_ipa_logical_blocks {
	IPA_LOGICAL_BLOCK_TOPLEVEL,
	IPA_LOGICAL_BLOCK_SHADER,
	IPA_LOGICAL_BLOCK_NEURAL,
	IPA_LOGICAL_BLOCK_NUM
};

static LIST_HEAD(ipa_model_client_list_head);

struct panthor_ipa_model_weight {
	enum ipa_block_type type;
	int ctr_off;
	s32 weight;
};

struct panthor_governor_power_model {
	struct devfreq_cooling_power dfc_power;
	struct thermal_cooling_device *cdev;
	struct panthor_governor_ipa_control *ipa_control;
	struct panthor_governor_ipa_client *client;
	struct device *dev;
	struct list_head link;
	unsigned long sampling_freq;

	u32 threshold_cycles;

	struct panthor_ipa_model {
		s32 reference_voltage;
		s32 scaling_factor;
		u32 nr_weights;
		struct panthor_ipa_model_weight *weights;
		struct regulator *regulator;
		bool enabled;
	} ipa_model;
};

static struct panthor_governor_power_model *__must_check
panthor_governor_get_device_power_model(struct device *dev)
{
	struct panthor_governor_power_model *model_entry, *next_model_entry;

	list_for_each_entry_safe(model_entry, next_model_entry, &ipa_model_client_list_head, link) {
		if (IS_ERR_OR_NULL(model_entry))
			continue;

		if (dev == model_entry->dev)
			return model_entry;
	}

	return NULL;
}

/**
 * scale_dynamic_power - Scale a dynamic power coefficient to an OPP
 * @c:       Dynamic model coefficient, in pW/(Hz V^2). Should be in range
 *		     0 < c < 2^26 to prevent overflow.
 * @freq:    Frequency, in Hz. Range: 2^23 < freq < 2^30 (~8MHz to ~1GHz)
 * @voltage: Voltage, in mV. Range: 2^9 < voltage < 2^13 (~0.5V to ~8V)
 *
 * Keep a record of the approximate range of each value at every stage of the
 * calculation, to ensure we don't overflow. This makes heavy use of the
 * approximations 1000 = 2^10 and 1000000 = 2^20, but does the actual
 * calculations in decimal for increased accuracy.
 *
 * Return: Power consumption, in mW. Range: 0 < p < 2^13 (0W to ~8W)
 */
static u32 scale_dynamic_power(const u32 c, const u32 freq, const u32 voltage)
{
	/* Range: 2^8 < v2 < 2^16 m(V^2) */
	const u32 v2 = (voltage * voltage) / 1000;

	/* Range: 2^3 < f_MHz < 2^10 MHz */
	const u32 f_MHz = freq / 1000000;

	/* Range: 2^11 < v2f_big < 2^26 kHz V^2 */
	const u32 v2f_big = v2 * f_MHz;

	/* Range: 2^1 < v2f < 2^16 MHz V^2 */
	const u32 v2f = v2f_big / 1000;

	/* Range (working backwards from next line): 0 < v2fc < 2^23 uW.
	 * Must be < 2^42 to avoid overflowing the return value.
	 */
	const u64 v2fc = (u64)c * (u64)v2f;

	/* Range: 0 < v2fc / 1000 < 2^13 mW */
	return div_u64(v2fc, 1000);
}

static enum panthor_ipa_logical_blocks physical_to_logical[IPA_BLOCK_TYPE_NUM] = {
	[IPA_BLOCK_TYPE_CSHW] = IPA_LOGICAL_BLOCK_TOPLEVEL,
	[IPA_BLOCK_TYPE_MEMSYS] = IPA_LOGICAL_BLOCK_TOPLEVEL,
	[IPA_BLOCK_TYPE_TILER] = IPA_LOGICAL_BLOCK_TOPLEVEL,
	[IPA_BLOCK_TYPE_SHADER] = IPA_LOGICAL_BLOCK_SHADER,
	[IPA_BLOCK_TYPE_NEURAL] = IPA_LOGICAL_BLOCK_NEURAL
};

/**
 * panthor_ipa_model_get_dynamic_coeff - Get the dynamic coefficients for the
 *                                        IPA power model.
 * @client: IPA client.
 * @ipa_model: IPA power model.
 * @coeffs: Array of coefficients to write the output to. The array must
 *          be @IPA_LOGICAL_BLOCK_NUM elements long.
 * @gpu_active_cycles: Value of GPU_ACTIVE counter
 *
 * Return:
 * - 0 on success
 * - -ERANGE on the minimum cycle threshold for the IPA model not being set and
 *   on overflow.
 * - -EOPNOTSUPP if the IPA model was not specified in the device tree
 */
static int panthor_ipa_model_get_dynamic_coeff(struct panthor_governor_ipa_client *client,
						struct panthor_ipa_model *ipa_model,
						u32 coeffs[IPA_LOGICAL_BLOCK_NUM],
						u64 gpu_active_cycles)
{
	s64 total_energies[IPA_LOGICAL_BLOCK_NUM] = { 0 };
	size_t i;
	u32 nr_counters;
	struct panthor_ipa_model_weight *weights;

	if (IS_ERR_OR_NULL(client))
		return -EINVAL;

	if (IS_ERR_OR_NULL(ipa_model))
		return -EINVAL;

	if (!ipa_model->enabled)
		return -EOPNOTSUPP;

	nr_counters = ipa_model->nr_weights;
	weights = ipa_model->weights;

	/* Range for the 'counter_value' is [0, 2^38)
	 * Range for the 'coeff' is [-2^21, 2^21]
	 * So range for the 'group_energy' is [-2^59, 2^59) and range for the
	 * 'total_energy' is +/- 2^59 * number of IPA counters per block (~8), i.e.
	 * [-2^63, 2^63).
	 */
	for (i = 0; i < nr_counters; i++) {
		struct panthor_ipa_model_weight *w = &weights[i];
		const s32 coeff = w->weight;
		const enum ipa_block_type kind = w->type;
		const s64 counter_value =
			panthor_governor_ipa_control_get_value(client, w->type, w->ctr_off);
		const s64 group_energy = counter_value * coeff;
		s64 *total_energy = &total_energies[physical_to_logical[kind]];

		if (counter_value > MAX_COUNTER_INCREMENT) {
			dev_warn(client->dev,
				 "Increment in counter %u of block %u more than expected",
				 w->ctr_off, w->type);
			return -ERANGE;
		}

		if (check_add_overflow(group_energy, *total_energy, total_energy)) {
			if ((*total_energy > 0) && (S64_MAX - *total_energy) < group_energy)
				*total_energy = S64_MAX;
			else if ((*total_energy < 0) && (S64_MIN - *total_energy) > group_energy)
				*total_energy = S64_MIN;
		}
	}

	for (i = 0; i < IPA_LOGICAL_BLOCK_NUM; i++) {
		const s64 total_energy = total_energies[i];
		/* Range: 0 <= coeff < 2^63 */
		u64 coeff = 0, coeff_mul = 0;

		if (total_energy >= 0)
			coeff = total_energy;
		else {
			coeffs[i] = 0;
			continue;
		}

		/* Range: 0 <= coeff < 2^63 (because active_cycles >= 1). However, this
		 * can be constrained further: the value of counters that are being
		 * used for dynamic power estimation can only increment by about 128
		 * maximum per clock cycle. This is because max number of shader
		 * cores is expected to be 32 (max number of L2 slices is expected to
		 * be 8) and some counters (per shader core) like SC_BEATS_RD_TEX_EXT &
		 * SC_EXEC_STARVE_ARITH can increment by 4 every clock cycle.
		 * Each "beat" is defined as 128 bits and each shader core can
		 * (currently) do 512 bits read and 512 bits write to/from the L2
		 * cache per cycle, so the SC_BEATS_RD_TEX_EXT counter can increment
		 * [0, 4] per shader core per cycle.
		 * We can thus write the range of 'coeff' in terms of active_cycles:
		 *
		 * coeff = SUM(coeffN * counterN * num_cores_for_counterN)
		 * coeff <= SUM(coeffN * counterN) * max_cores
		 * coeff <= num_IPA_groups * max_coeff * max_counter * max_cores
		 *       (substitute max_counter = 2^2 * active_cycles)
		 * coeff <= num_IPA_groups * max_coeff * 2^2 * active_cycles * max_cores
		 * coeff <=    2^4         *    2^21   * 2^2 * active_cycles * 2^5
		 * coeff <= 2^32 * active_cycles
		 *
		 * So after the division: 0 <= coeff <= 2^32
		 */
		coeff = div_u64(coeff, gpu_active_cycles);

		/* Not all models were derived at the same reference voltage. Voltage
		 * scaling is done by multiplying by V^2, so we need to *divide* by
		 * Vref^2 here.
		 * Range: 0 <= coeff <= 2^35
		 */
		coeff = div_u64(coeff * 1000, max(ipa_model->reference_voltage, 1));
		/* Range: 0 <= coeff <= 2^38 */
		coeff = div_u64(coeff * 1000, max(ipa_model->reference_voltage, 1));

		/* Scale by user-specified integer factor.
		 * Range: 0 <= coeff_mul < 2^43
		 */
		coeff_mul = coeff * (u64)ipa_model->scaling_factor;

		/* The power models have results with units
		 * mW/(MHz V^2), i.e. nW/(Hz V^2). With precision of 1/1000000, this
		 * becomes fW/(Hz V^2), which are the units of coeff_mul. However,
		 * scale_dynamic_power() expects units of pW/(Hz V^2), so divide
		 * by 1000.
		 * Range: 0 <= coeff_mul < 2^33
		 */
		coeff_mul = div_u64(coeff_mul, 1000u);

		/* Clamp to a sensible range - 2^16 gives about 14W at 400MHz/750mV */
		coeffs[i] = clamp(coeff_mul, (u64)0, (u64)1 << 16);
	}

	return 0;
}

/**
 * panthor_power_model_get_device_freq - Get the top-level clock frequency.
 *
 * @power_model:    Power model structure
 * @top_level_freq: Output frequency.
 *
 * The output @top_level_freq should only be used when the return value is zero.
 *
 * Return:
 *  * 0 on success.
 *  * -ENODEV on missing top-level block.
 */
static int panthor_power_model_get_device_freq(struct panthor_governor_power_model *power_model,
						unsigned long *top_level_freq)
{
	struct clk *clk = clk_get(power_model->dev, NULL);
	unsigned long freq;

	if (WARN(IS_ERR_OR_NULL(clk), "Missing clock entries"))
		return -ENODEV;

	freq = clk_get_rate(clk);
	clk_put(clk);

	*top_level_freq = freq;

	return 0;
}

static int panthor_power_model_get_device_volt(struct panthor_governor_power_model *power_model,
						 unsigned long volts[IPA_LOGICAL_BLOCK_NUM])
{
	int ret = regulator_get_voltage(power_model->ipa_model.regulator);
	size_t i;

	if (ret < 0)
		return ret;

	for (i = 0; i < IPA_LOGICAL_BLOCK_NUM; i++)
		volts[i] = div_u64((u64)ret, 1000);

	return 0;
}

/**
 * panthor_governor_ipa_power_get_real - Get the real power usage of the GPU
 *                                        over the sampling period.
 * @df: Pointer to the devfreq device.
 * @power: The output power in mW.
 * @freq: The nominal frequency of the device in Hz.
 * @voltage: The nominal voltage in mV.
 *
 * Return: 0 on success, error code otherwise.
 */
static int panthor_governor_ipa_power_get_real(struct devfreq *df, u32 *power, unsigned long freq,
						unsigned long voltage)
{
	struct panthor_governor_power_model *power_model =
		panthor_governor_get_device_power_model(df->dev.parent);
	unsigned long top_level_freq = 0;
	unsigned long volts[IPA_LOGICAL_BLOCK_NUM] = { 0 };
	u32 power_coeffs[IPA_LOGICAL_BLOCK_NUM] = { 0 };
	u64 gpu_active_cycles;
	int err = 0;
	int i;

	if (IS_ERR_OR_NULL(power_model))
		return -EINVAL;

	*power = 0;

	/* Return early to avoid register access if device is not active
	 * In this case, estimated power usage is 0.
	 */
	if (pm_runtime_get_if_in_use(power_model->client->dev) <= 0)
		return 0;

	guard(mutex)(&df->lock);

	panthor_governor_ipa_control_get_values(power_model->client);

	err = panthor_power_model_get_device_freq(power_model, &top_level_freq);
	if (err)
		goto exit;

	if (top_level_freq != power_model->sampling_freq) {
		power_model->sampling_freq = top_level_freq;
		err = -EAGAIN;
		goto exit;
	}

	err = panthor_power_model_get_device_volt(power_model, volts);
	if (err)
		goto exit;

	gpu_active_cycles = panthor_governor_ipa_control_get_value(power_model->client,
								    IPA_BLOCK_TYPE_CSHW,
								    GOV_IPA_CONTROL_GPU_ACTIVE_IDX);

	/* Estimated power usage is 0 if GPU_ACTIVE counter is less than the threshold */
	if (gpu_active_cycles < power_model->threshold_cycles) {
		dev_dbg(power_model->client->dev,
			"GPU_ACTIVE(%llu) < threshold_cycles(%u), power usage 0",
			gpu_active_cycles, power_model->threshold_cycles);
		goto exit;
	}

	if (panthor_ipa_model_get_dynamic_coeff(power_model->client, &power_model->ipa_model,
						 power_coeffs, gpu_active_cycles)) {
		err = -EINVAL;
		goto exit;
	}

	for (i = 0; i < IPA_LOGICAL_BLOCK_NUM; i++)
		*power += scale_dynamic_power(power_coeffs[i], top_level_freq, volts[i]);

	*power = mul_u64_u32_div((u64)df->last_status.busy_time, *power,
				 max_t(u64, df->last_status.total_time, 1));

	trace_panthor_governor_real_power(power_model->dev, *power, freq, voltage);

exit:
	pm_runtime_put(power_model->client->dev);
	return err;
}

static bool cooling_device_phandle_found(struct device *dev, struct device_node *map)
{
	bool found = false;
	int i, cnt_cd = of_count_phandle_with_args(map, "cooling-device", "#cooling-cells");

	for (i = 0; (i < cnt_cd) && !found; i++) {
		struct of_phandle_args cdev;

		if (of_parse_phandle_with_args(map,
					       "cooling-device",
					       "#cooling-cells",
					       i, &cdev))
			continue;

		/* found phandle pointing to governor */
		if (dev->of_node == cdev.np)
			found = true;

		of_node_put(cdev.np);
	}

	return found;
}

static bool panthor_governor_search_tz(struct device *dev)
{
	struct device_node *tzs = NULL, *tz, *cooling_maps, *map;
	struct thermal_zone_device *tzd = ERR_PTR(-ENODEV);

	tzs = of_find_node_by_name(NULL, "thermal-zones");
	if (!tzs)
		return false;

	for_each_child_of_node(tzs, tz) {
		cooling_maps = of_get_child_by_name(tz, "cooling-maps");
		if (!cooling_maps)
			continue;

		for_each_child_of_node(cooling_maps, map) {
			if (!cooling_device_phandle_found(dev, map))
				continue;

			tzd = thermal_zone_get_zone_by_name(tz->name);

			of_node_put(cooling_maps);
			of_node_put(map);
			of_node_put(tz);
			goto exit;
		}
		of_node_put(cooling_maps);
	}

exit:
	of_node_put(tzs);

	if (!IS_ERR(tzd)) {
		dev_info(dev, "Thermal zone (%s) found", thermal_zone_device_type(tzd));
		return true;
	}

	return false;
}

static int panthor_ipa_model_init(struct device *dev, struct device_node *node,
				   struct panthor_ipa_model *const ipa_model)
{
	struct device_node *ipa_node = of_get_child_by_name(node, "ipa-model");
	const char *regulator_name = NULL;
	size_t offset = 0;
	int err;
	int i;

	if (!ipa_node) {
		dev_err(dev, "Could not find ipa-model child node");
		return -EOPNOTSUPP;
	}

	err = of_property_read_s32(ipa_node, "scale", &ipa_model->scaling_factor);
	if (err) {
		dev_err(dev, "Failed to read s32 property \"scale\", err = %d", err);
		goto exit;
	}

	err = of_property_read_s32(ipa_node, "reference-voltage", &ipa_model->reference_voltage);
	if (err) {
		dev_err(dev, "Failed to read s32 property \"reference-voltage\", err = %d", err);
		goto exit;
	}

	err = of_property_read_u32(ipa_node, "#model-weights", &ipa_model->nr_weights);
	if (err) {
		dev_err(dev, "Failed to read u32 property \"#model-weights\", err = %d", err);
		goto exit;
	}

	ipa_model->weights = devm_kmalloc_array(dev, ipa_model->nr_weights,
						sizeof(*ipa_model->weights), __GFP_ZERO);

	if (IS_ERR_OR_NULL(ipa_model->weights)) {
		err = -EINVAL;
		goto exit;
	}

	for (i = 0; i < ipa_model->nr_weights; i++, offset += 3) {
		struct panthor_ipa_model_weight *weight = &ipa_model->weights[i];
		u32 val;

		err = of_property_read_u32_index(ipa_node, "model-weights", offset, &val);
		if (err)
			goto free_weights_array;

		if (val >= IPA_BLOCK_TYPE_NUM) {
			dev_err(dev,
				"Invalid block selection (%d) at offset %zu of power-model DTB",
				val, offset);

			err = -EINVAL;
			goto free_weights_array;
		}

		weight->type = val;

		err = of_property_read_u32_index(ipa_node, "model-weights", offset + 1, &val);
		if (err)
			goto free_weights_array;

		if (val >= U8_MAX) {
			dev_err(dev,
				"Invalid counter selection (%d) at offset %zu of power-model DTB",
				val, offset + 1);

			err = -EINVAL;
			goto free_weights_array;
		}

		weight->ctr_off = val;

		err = of_property_read_u32_index(ipa_node, "model-weights", offset + 2, &val);
		if (err) {
			dev_err(dev, "Could not parse offset %zu, err = %d", offset + 2, err);

			err = -EINVAL;
			goto free_weights_array;
		}

		weight->weight = (s32)val;
	}

	err = of_property_read_string_index(dev->of_node, "clock-names", 0, &regulator_name);
	if (err) {
		dev_err(dev, "Could not parse regulator name, err = %d", err);

		goto free_weights_array;
	}

	ipa_model->regulator = devm_regulator_get_optional(dev, regulator_name);
	if (IS_ERR(ipa_model->regulator)) {
		err = PTR_ERR(ipa_model->regulator);
		ipa_model->regulator = NULL;
		dev_err(dev, "Failed to get %s-supply, err = %d", regulator_name, err);

		goto free_weights_array;
	}

	ipa_model->enabled = true;
	of_node_put(ipa_node);

	return 0;

free_weights_array:
	devm_kfree(dev, ipa_model->weights);
	ipa_model->weights = NULL;
exit:
	of_node_put(ipa_node);
	return err;
}

static void panthor_ipa_model_term(struct device *dev, struct panthor_ipa_model *const ipa_model)
{
	if (ipa_model->regulator) {
		devm_regulator_put(ipa_model->regulator);
		ipa_model->regulator = NULL;
	}

	devm_kfree(dev, ipa_model->weights);
	ipa_model->weights = NULL;
}

static int panthor_ipa_model_request_counters(struct panthor_governor_ipa_client *client,
					       struct panthor_ipa_model *ipa_model)
{
	struct panthor_ipa_model_weight *weights;
	int nr_weights;
	int ret = 0;
	int i;

	if (IS_ERR_OR_NULL(client) || IS_ERR_OR_NULL(ipa_model))
		return -EINVAL;

	weights = ipa_model->weights;
	nr_weights = ipa_model->nr_weights;

	for (i = 0; i < nr_weights; i++) {
		const struct panthor_ipa_model_weight *weight = &weights[i];
		const enum ipa_block_type type = weight->type;
		const u8 off = weight->ctr_off;

		/* Skip initializing GPU_ACTIVE counter if it's already enabled */
		if (((type == IPA_BLOCK_TYPE_CSHW) && (off == GOV_IPA_CONTROL_GPU_ACTIVE_IDX)) &&
		    panthor_governor_ipa_control_counter_enabled(client, type, off))
			continue;

		ret = panthor_governor_ipa_control_counters_init(client, type, off);

		if (ret)
			break;
	}

	return ret;
}

static int panthor_power_model_init_global_props(struct device *dev, struct device_node *node,
						  struct panthor_governor_power_model *power_model)
{
	int err = of_property_read_u32(node, "threshold-cycles", &power_model->threshold_cycles);

	if (err)
		dev_err(dev, "Failed to read u32 property \"threshold-cycles\", err = %d", err);

	return err;
}

int __must_check panthor_governor_ipa_power_model_init(struct panthor_governor_ipa_client *client)
{
	struct panthor_governor_power_model *power_model;
	struct panthor_ipa_model *ipa_model;
	struct devfreq *dfdev;
	struct device_node *node, *power_model_node;
	struct panthor_governor_ipa_control *ipa_control;
	unsigned long freq;
	int err;

	if (IS_ERR_OR_NULL(client))
		return -EINVAL;

	if (!panthor_governor_search_tz(client->dev)) {
		dev_info(client->dev, "Thermal zone not found. Skip power model init");
		return -EOPNOTSUPP;
	}

	node = client->dev->of_node;
	ipa_control = client->private_data;

	if (!node)
		return -EINVAL;

	of_node_get(node);

	power_model_node = of_parse_phandle(node, "power-model", 0);
	if (IS_ERR_OR_NULL(power_model_node)) {
		err = -EOPNOTSUPP;
		goto term_device_node;
	}

	power_model = devm_kzalloc(client->dev, sizeof(*power_model), GFP_KERNEL);

	if (IS_ERR_OR_NULL(power_model)) {
		err = IS_ERR(power_model) ? PTR_ERR(power_model) : -EINVAL;

		dev_err(client->dev, "Could not allocate power model, err = %d", err);

		goto term_power_node;
	}

	power_model->client = client;
	power_model->ipa_control = ipa_control;
	power_model->dev = client->dev;

	err = panthor_power_model_init_global_props(client->dev, power_model_node, power_model);
	if (err) {
		dev_err(client->dev, "Could not parse global model properties!");

		goto term_power_model;
	}

	ipa_model = &power_model->ipa_model;

	err = panthor_ipa_model_init(client->dev, power_model_node, ipa_model);

	dev_info(client->dev, "IPA_MODEL STATUS=%u", (bool)!err);

	if (err)
		goto term_power_model;

	err = panthor_ipa_model_request_counters(client, ipa_model);
	if (err) {
		dev_err(client->dev, "Could not request counters for IPA power models!");
		goto unregister_client_funcs_dfc_power;
	}

	err = panthor_power_model_get_device_freq(power_model, &freq);
	if (err) {
		dev_err(client->dev,
			"Could not get starting frequency for IPA power models!");
		goto unregister_client_funcs_dfc_power;
	}

	/* We are only interested in the top-level clock frequency, as that is the one
	 * we use to normalize GPU_ACTIVE.
	 */
	power_model->sampling_freq = freq;

	power_model->dfc_power.get_real_power = &panthor_governor_ipa_power_get_real;


	dfdev = devfreq_get_devfreq_by_node(client->dev->of_node);
	if (WARN_ON(IS_ERR_OR_NULL(dfdev))) {
		err = IS_ERR(dfdev) ? PTR_ERR(dfdev) : -EINVAL;

		goto unregister_client_funcs_dfc_power;
	}

	power_model->cdev = devfreq_cooling_em_register(dfdev, &power_model->dfc_power);

	if (IS_ERR_OR_NULL(power_model->cdev)) {
		err = PTR_ERR_OR_ZERO(power_model->cdev);
		dev_err(client->dev, "Failed to register cooling device: err = %d", err);

		goto unregister_client_funcs_dfc_power;
	}

	list_add(&power_model->link, &ipa_model_client_list_head);

	of_node_put(power_model_node);
	of_node_put(node);

	return 0;

unregister_client_funcs_dfc_power:
	power_model->dfc_power.get_real_power = NULL;
term_power_model:

	devm_kfree(client->dev, power_model);

term_power_node:
	of_node_put(power_model_node);

term_device_node:
	of_node_put(node);

	return err;
}

void panthor_governor_ipa_power_model_term(struct panthor_governor_ipa_client *client)
{
	struct panthor_governor_power_model *power_model =
		panthor_governor_get_device_power_model(client->dev);

	if (IS_ERR_OR_NULL(power_model))
		return;

	if (!IS_ERR_OR_NULL(power_model->cdev)) {
		devfreq_cooling_unregister(power_model->cdev);
		power_model->cdev = NULL;
	}

	power_model->dfc_power.get_real_power = NULL;

	list_del_init(&power_model->link);

	panthor_ipa_model_term(client->dev, &power_model->ipa_model);

	devm_kfree(client->dev, power_model);
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_GOVERNOR_TEST)
struct devfreq_cooling_power *__must_check
panthor_governor_get_devfreq_cooling_power(struct device *dev)
{
	struct panthor_governor_power_model *pm = panthor_governor_get_device_power_model(dev);

	if (IS_ERR_OR_NULL(pm))
		return NULL;

	return &pm->dfc_power;
}
EXPORT_SYMBOL(panthor_governor_get_devfreq_cooling_power);

struct thermal_cooling_device *__must_check
panthor_governor_get_thermal_cooling_device(struct device *dev)
{
	struct panthor_governor_power_model *pm = panthor_governor_get_device_power_model(dev);

	if (IS_ERR_OR_NULL(pm))
		return NULL;

	return pm->cdev;
}
EXPORT_SYMBOL(panthor_governor_get_thermal_cooling_device);
#endif
