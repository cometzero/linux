// SPDX-License-Identifier: GPL-2.0-only
/* Local diagnostic: invoke real TF-A PSCI standby, not physical PPU FULL_RET. */
#include <linux/arm-smccc.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <uapi/linux/psci.h>
#include <linux/workqueue.h>
#include <asm/sysreg.h>

#define RDASPEN_EXT_STANDBY_ID 1U
#define AP_CORES 16
#define DELAY_NS (10 * NSEC_PER_MSEC)

struct retention_result {
	unsigned int cpu, calls;
	long ret;
	u64 elapsed_ns, mpidr;
	bool timer_fired, context_ok, reached_deadline;
};

struct timer_probe {
	struct hrtimer timer;
	struct completion done;
	unsigned int cpu;
};

static struct retention_result results[AP_CORES];
static unsigned int result_count;
static u32 standby_state;

static enum hrtimer_restart timer_expired(struct hrtimer *timer)
{
	struct timer_probe *probe = container_of(timer, struct timer_probe, timer);

	probe->cpu = raw_smp_processor_id();
	complete(&probe->done);
	return HRTIMER_NORESTART;
}

static long standby_probe(void *arg)
{
	struct retention_result *result = arg;
	struct timer_probe probe;
	struct arm_smccc_res response;
	ktime_t start, deadline;
	unsigned long flags;
	register unsigned long sentinel asm("x19") = 0x5a19cafe;

	result->mpidr = read_sysreg(mpidr_el1);
	result->context_ok = true;
	init_completion(&probe.done);
	hrtimer_setup(&probe.timer, timer_expired, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS_PINNED);
	start = ktime_get();
	deadline = ktime_add_ns(start, DELAY_NS);
	hrtimer_start(&probe.timer, deadline, HRTIMER_MODE_ABS_PINNED);
	do {
		local_irq_save(flags);
		asm volatile("" : "+r" (sentinel));
		arm_smccc_smc(PSCI_0_2_FN64_CPU_SUSPEND, standby_state, 0, 0,
			      0, 0, 0, 0, &response);
		asm volatile("" : "+r" (sentinel));
		result->calls++;
		result->ret = (long)response.a0;
		result->context_ok &= sentinel == 0x5a19cafe &&
			read_sysreg(mpidr_el1) == result->mpidr;
		result->reached_deadline = !ktime_before(ktime_get(), deadline);
		local_irq_restore(flags);
		/* Other IRQs may resume standby before the pinned timer expires. */
	} while (!result->ret && !result->reached_deadline &&
		 result->calls < 64);
	result->elapsed_ns = ktime_to_ns(ktime_sub(ktime_get(), start));
	result->timer_fired = wait_for_completion_timeout(&probe.done, HZ) &&
		probe.cpu == result->cpu;
	hrtimer_cancel(&probe.timer);
	return 0;
}

static int result_get(char *buffer, const struct kernel_param *parameter)
{
	unsigned int i;
	int length = 0;

	for (i = 0; i < result_count; i++) {
		const struct retention_result *r = &results[i];

		length += scnprintf(buffer + length, PAGE_SIZE - length,
			"cpu=%u ret=%ld calls=%u elapsed_ns=%llu timer=%u "
			"context=%u deadline=%u mpidr=%llx state=%u\n", r->cpu, r->ret,
			r->calls, r->elapsed_ns, r->timer_fired, r->context_ok,
			r->reached_deadline, r->mpidr, standby_state);
	}
	return length;
}

static const struct kernel_param_ops result_ops = { .get = result_get };
module_param_cb(result, &result_ops, NULL, 0444);
MODULE_PARM_DESC(result, "Actual PSCI standby outcomes, one line per AP CPU");

static int __init retention_init(void)
{
	struct arm_smccc_res response;
	unsigned int cpu;
	int features, ret = 0;

	if (!of_machine_is_compatible("arm,rdaspen"))
		return -ENODEV;

	/*
	 * RD-Aspen's extended TF-A idle-state table uses core retention ID 1.
	 * Its original-format firmware accepts only ID 0 for core standby.
	 * The AP device tree describes power-down states, not this standby.
	 */
	arm_smccc_smc(PSCI_1_0_FN_PSCI_FEATURES, PSCI_0_2_FN64_CPU_SUSPEND,
		      0, 0, 0, 0, 0, 0, &response);
	features = (int)response.a0;
	if (features < 0)
		return -EOPNOTSUPP;
	standby_state = features & PSCI_1_0_FEATURES_CPU_SUSPEND_PF_MASK ?
			RDASPEN_EXT_STANDBY_ID : 0;

	cpus_read_lock();
	if (num_online_cpus() != AP_CORES || nr_cpu_ids > AP_CORES) {
		ret = -EINVAL;
		goto out;
	}
	for_each_online_cpu(cpu) {
		struct retention_result *result = &results[result_count];

		result->cpu = cpu;
		ret = work_on_cpu(cpu, standby_probe, result);
		if (ret)
			break;
		result_count++;
	}
out:
	cpus_read_unlock();
	return ret;
}

static void __exit retention_exit(void)
{
}

module_init(retention_init);
module_exit(retention_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Local AP16 real PSCI standby diagnostic, no physical RET claim");
