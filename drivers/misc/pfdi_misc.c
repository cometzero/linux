/*
 * SPDX-FileCopyrightText: <text>Copyright 2025-2026 Arm Limited and/or its
 * affiliates <open-source-office@arm.com></text>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * ARM Platform Fault Detection Interface (PFDI) driver.
 *
 */

#include <asm-generic/errno.h>
#include <linux/arm-smccc.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/kthread.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/wait.h>

/* Default wait time for SMC call */
#define PFDI_TIMEOUT_JIFFIES msecs_to_jiffies(25)

/*
 * Helper macro to invoke a kthread work function,
 *
 * cpu       – CPU number
 * fn        – handler function (for kthread queuing)
 * timeout   – jiffies timeout
 * result    – desired return value
 */
#define PFDI_WORKER_CALL(cpu, fn, timeout, result)				\
	({									\
		int __ret = pfdi_thread_worker(cpu, fn, timeout);		\
		if (__ret) {							\
			pr_warn_ratelimited("PFDI %s timed out on CPU %u\n",	\
					    #fn, cpu);				\
		} else {							\
			__ret = (result);					\
		}								\
		__ret;								\
	})

/* Platform Fault Detection Interface (PFDI) SMC function identifiers */
#define PFDI_VERSION			0xC40002D0
#define PFDI_FEATURES			0xC40002D1
#define PFDI_PE_TEST_ID			0xC40002D2
#define PFDI_PE_TEST_PART_COUNT		0xC40002D3
#define PFDI_PE_TEST_RUN		0xC40002D4
#define PFDI_PE_TEST_RESULT		0xC40002D5
#define PFDI_FW_CHECK			0xC40002D6
#define PFDI_FORCE_ERROR		0xC40002D7

/* Platform Fault Detection Interface (PFDI) standard return codes */
enum pfdi_ret_value {
	PFDI_TEST_COUNT_ZERO = -8,
	PFDI_UNKNOWN = -7,
	PFDI_NOT_RUN = -6,
	PFDI_ERROR = -5,
	PFDI_FAULT_FOUND = -4,
	PFDI_INVALID_PARAMETERS = -3,
	RESERVED_ERROR_ID = -2,
	PFDI_NOT_SUPPORTED = -1,
	PFDI_SUCCESS = 0,
};

/* PFDI test run range: start and end test IDs */
struct pfdi_test_range {
	uint64_t start;
	uint64_t end;
};

struct pfd_test_payload {
	struct pfdi_test_range range;
	uint64_t ft_id;
};

/* PFDI force error: SMC function id and error code */
struct pfdi_smc_error {
	uint32_t smc_id;
	int32_t error_id;
};

#define IOCTL_PFDI_PE_TEST_ID		_IOR('P', 1, uint64_t)
#define IOCTL_PFDI_PE_TEST_RUN		_IOWR('P', 2, struct pfd_test_payload)
#define IOCTL_PFDI_PE_TEST_PART_COUNT	_IO('P', 3)
#define IOCTL_PFDI_PE_TEST_RESULT	_IOR('P', 4, uint64_t)
#define IOCTL_PFDI_FW_CHECK		_IO('P', 5)
#define IOCTL_PFDI_FORCE_ERROR		_IOW('P', 6, struct pfdi_smc_error)

#define PFDI_MAJOR_VER_SHIFT (16)
#define PFDI_MAJOR_VER_MASK (0x7FFF)
#define PFDI_MINOR_VER_MASK (0xFFFF)
#define PFDI_FW_VERSION(major, minor)						\
	(((uint64_t)((major) & PFDI_MAJOR_VER_MASK) << PFDI_MAJOR_VER_SHIFT) |	\
	 ((uint64_t)(minor) & PFDI_MINOR_VER_MASK))

static const struct {
	uint32_t index;
	uint32_t smc_id;
} pfdi_feature_map[] = {
	/* Add/Remove/Update in case of changes in PFDI SMC function mappings */
	{0, PFDI_VERSION},
	{1, PFDI_FEATURES},
	{2, PFDI_PE_TEST_ID},
	{3, PFDI_PE_TEST_PART_COUNT},
	{4, PFDI_PE_TEST_RUN},
	{5, PFDI_PE_TEST_RESULT},
	{6, PFDI_FW_CHECK},
	{7, PFDI_FORCE_ERROR}};

struct pfdi_per_cpu_info {
	atomic_t run_inprogress;
	atomic_t open_count;
	struct mutex pfdi_mutex;
	struct rw_semaphore lifecycle_lock;
	struct pfdi_test_range ongoing_run_range;
	wait_queue_head_t pfdi_run_wait;
	unsigned long generation;
	bool online;
};

struct pfdi_file_ctx {
	unsigned int cpu_id;
	unsigned long generation;
};

struct pfdi_cpu_worker {
	struct kthread_work work;
	struct completion done;
	struct mutex pfdi_worker_lock;
	struct pfdi_smc_error error;
	struct pfd_test_payload payload;
	struct arm_smccc_res smc_ret;
	int result;
};

/* Per-CPU kthread worker */
static DEFINE_PER_CPU(struct kthread_worker *, pfdi_worker);
/* Per-CPU miscellaneous device instance */
static DEFINE_PER_CPU(struct miscdevice, arm_pfdi_misc_device);
/* Per-CPU work queue context: executes SMC calls */
static DEFINE_PER_CPU(struct pfdi_cpu_worker, pfdi_worker_ctx);
/* Per-CPU configuration and I/O state information */
static DEFINE_PER_CPU(struct pfdi_per_cpu_info, cpu_info);

static enum cpuhp_state pfdi_cpuhp_state;

/* Default pfdi_wait_timeout : 60ms */
static unsigned int pfdi_wait_timeout_ms = 60;
module_param(pfdi_wait_timeout_ms, uint, 0444);
MODULE_PARM_DESC(pfdi_wait_timeout_ms,
	"Maximum time (ms) to wait for an ongoing PFDI test before timing out");

/* Default maximum client number is 10 */
static unsigned int pfdi_max_clients = 10;
module_param(pfdi_max_clients, uint, 0444);
MODULE_PARM_DESC(pfdi_max_clients,
		"Maximum number of simultaneous openers allowed per-CPU");

static __always_inline int pfdi_to_linux_errno(int err)
{
	switch (err) {
	case PFDI_SUCCESS:
		return 0;
	case PFDI_NOT_SUPPORTED:
		return -EOPNOTSUPP;
	case PFDI_INVALID_PARAMETERS:
	case RESERVED_ERROR_ID:
		return -EINVAL;
	case PFDI_NOT_RUN:
	case PFDI_TEST_COUNT_ZERO:
		return -EAGAIN;
	case PFDI_ERROR:
	case PFDI_UNKNOWN:
		return -EIO;
	case PFDI_FAULT_FOUND:
		return -EFAULT;
	}
	return -EINVAL;
}

static struct arm_smccc_res arm_pfdi_smc_call(uint32_t smc_fid, uint64_t x1,
						uint64_t x2, uint64_t x3,
						uint64_t x4)
{
	struct arm_smccc_res res;

	arm_smccc_smc(smc_fid, x1, x2, x3, x4, 0, 0, 0, &res);
	return res;
}

static struct arm_smccc_res pfdi_smc_version(void)
{
	return arm_pfdi_smc_call(PFDI_VERSION, 0, 0, 0, 0);
}

static int pfdi_smc_feature(uint32_t features)
{
	return (int)arm_pfdi_smc_call(PFDI_FEATURES,
					pfdi_feature_map[features].smc_id, 0, 0,
					0).a0;
}

static int pfdi_thread_worker(unsigned int cpu,
				void (*handler)(struct kthread_work *work),
				unsigned long timeout)
{
	int ret = 0;
	struct kthread_worker *worker;
	struct pfdi_cpu_worker *worker_ctx = &per_cpu(pfdi_worker_ctx, cpu);

	mutex_lock(&worker_ctx->pfdi_worker_lock);
	worker = per_cpu(pfdi_worker, cpu);
	if (!worker) {
		mutex_unlock(&worker_ctx->pfdi_worker_lock);
		return -ENODEV;
	}

	reinit_completion(&worker_ctx->done);
	kthread_init_work(&worker_ctx->work, handler);
	kthread_queue_work(worker, &worker_ctx->work);

	if (!wait_for_completion_timeout(&worker_ctx->done, timeout)) {
		ret = -ETIME;
		kthread_cancel_work_sync(&worker_ctx->work);
	}

	mutex_unlock(&worker_ctx->pfdi_worker_lock);
	return ret;
}

static void pfdi_pe_get_test_id_fn(struct kthread_work *work)
{
	struct pfdi_cpu_worker *worker_ctx =
		container_of(work, struct pfdi_cpu_worker, work);

	worker_ctx->smc_ret = arm_pfdi_smc_call(PFDI_PE_TEST_ID, 0, 0, 0, 0);

	complete(&worker_ctx->done);
}

static int pfdi_pe_get_test_id(unsigned int cpu, uint64_t *lib_info)
{
	int ret;
	struct pfdi_cpu_worker *worker_ctx;

	worker_ctx = &per_cpu(pfdi_worker_ctx, cpu);

	ret = pfdi_thread_worker(
		cpu, pfdi_pe_get_test_id_fn, PFDI_TIMEOUT_JIFFIES);
	if (ret)
		pr_err("PFDI test execution timed out on CPU %u\n", cpu);
	else {
		ret = (int)worker_ctx->smc_ret.a0;
		if (ret == PFDI_SUCCESS)
			*lib_info = worker_ctx->smc_ret.a1;
	}

	return pfdi_to_linux_errno(ret);
}

static void pfdi_pe_get_test_count_fn(struct kthread_work *work)
{
	struct pfdi_cpu_worker *worker_ctx =
		container_of(work, struct pfdi_cpu_worker, work);

	worker_ctx->result =
		arm_pfdi_smc_call(PFDI_PE_TEST_PART_COUNT, 0, 0, 0, 0).a0;

	complete(&worker_ctx->done);
}

static int pfdi_get_pe_test_count(unsigned int cpu)
{
	int ret;

	ret = PFDI_WORKER_CALL(cpu, pfdi_pe_get_test_count_fn,
				PFDI_TIMEOUT_JIFFIES,
				per_cpu(pfdi_worker_ctx, cpu).result);
	if (ret > 0)
		return ret;

	return pfdi_to_linux_errno(ret);
}

static void pfdi_pe_fw_check_fn(struct kthread_work *work)
{
	struct pfdi_cpu_worker *worker_ctx =
		container_of(work, struct pfdi_cpu_worker, work);

	worker_ctx->result = arm_pfdi_smc_call(PFDI_FW_CHECK, 0, 0, 0, 0).a0;

	complete(&worker_ctx->done);
}

static int pfdi_pe_fw_check(unsigned int cpu)
{
	int ret;

	ret = PFDI_WORKER_CALL(cpu, pfdi_pe_fw_check_fn, PFDI_TIMEOUT_JIFFIES,
				per_cpu(pfdi_worker_ctx, cpu).result);

	return pfdi_to_linux_errno(ret);
}

static void pfdi_pe_oor_res_fn(struct kthread_work *work)
{
	struct pfdi_cpu_worker *worker_ctx =
		container_of(work, struct pfdi_cpu_worker, work);

	worker_ctx->smc_ret = arm_pfdi_smc_call(PFDI_PE_TEST_RESULT, 0, 0, 0, 0);

	complete(&worker_ctx->done);
}

static int pfdi_pe_get_oor_result(unsigned int cpu, uint64_t *ft_id)
{
	int ret;
	struct pfdi_cpu_worker *worker_ctx;

	worker_ctx = &per_cpu(pfdi_worker_ctx, cpu);

	ret = pfdi_thread_worker(cpu,
		pfdi_pe_oor_res_fn, PFDI_TIMEOUT_JIFFIES);
	if (ret)
		pr_err("PFDI test execution timed out on CPU %u\n", cpu);
	else {
		ret = (int)worker_ctx->smc_ret.a0;
		if (ret == PFDI_FAULT_FOUND)
			*ft_id = worker_ctx->smc_ret.a1;
	}

	return pfdi_to_linux_errno(ret);
}

static void pfdi_pe_force_error_fn(struct kthread_work *work)
{
	struct pfdi_cpu_worker *worker_ctx =
		container_of(work, struct pfdi_cpu_worker, work);
	struct arm_smccc_res res = arm_pfdi_smc_call(PFDI_FORCE_ERROR,
					pfdi_feature_map[worker_ctx->error.smc_id].smc_id,
					worker_ctx->error.error_id, 0, 0);
	worker_ctx->result = (int)res.a0;
	complete(&worker_ctx->done);
}

static int pfdi_pe_force_error(unsigned int cpu, struct pfdi_smc_error *error_info)
{
	int ret;
	struct pfdi_cpu_worker *worker_ctx;

	/* Check that the SMC ID is within the valid range */
	if (error_info->smc_id >= ARRAY_SIZE(pfdi_feature_map)) {
		pr_err("Invalid smc_id: %u\n", error_info->smc_id);
		return -EINVAL;
	}

	/* Check that the error_id is within the valid range(enum pfdi_ret_value) */
	if (error_info->error_id < PFDI_TEST_COUNT_ZERO ||
	    error_info->error_id > PFDI_SUCCESS ||
	    error_info->error_id == RESERVED_ERROR_ID) {
		pr_err("Invalid error_id: %d\n", error_info->error_id);
		return -EINVAL;
	}

	worker_ctx = &per_cpu(pfdi_worker_ctx, cpu);
	worker_ctx->error = *error_info;

	ret = PFDI_WORKER_CALL(cpu, pfdi_pe_force_error_fn, PFDI_TIMEOUT_JIFFIES,
			      worker_ctx->result);

	return pfdi_to_linux_errno(ret);
}

static bool are_params_equal(const struct pfdi_test_range *curr,
				const struct pfdi_test_range *prev)
{
	return (curr->start == prev->start && curr->end == prev->end);
}

static void pfdi_pe_run_exec_fn(struct kthread_work *work)
{
	struct pfdi_cpu_worker *worker_ctx =
		container_of(work, struct pfdi_cpu_worker, work);
	struct arm_smccc_res smc_ret =
		arm_pfdi_smc_call(PFDI_PE_TEST_RUN, worker_ctx->payload.range.start,
				  worker_ctx->payload.range.end, 0, 0);

	if ((int)smc_ret.a0 == PFDI_FAULT_FOUND)
		worker_ctx->payload.ft_id = (int)smc_ret.a1;

	worker_ctx->result = (int)smc_ret.a0;

	complete(&worker_ctx->done);
}

/**
 * This function uses a mutex and atomic flag to ensure that concurrent
 * test runs are serialized. If the same parameters are already in progress,
 * it returns -EBUSY. Otherwise, it waits (with a timeout) for any ongoing
 * test to complete before starting a new one.
 */
static int pfdi_pe_test_run(unsigned int cpu_id, struct pfd_test_payload *payload)
{
	int ret;
	unsigned long timeout;
	struct pfdi_per_cpu_info *cpu_info_ptr;
	struct pfdi_cpu_worker *worker_ctx;
	unsigned int cpu = cpu_id;

	cpu_info_ptr = per_cpu_ptr(&cpu_info, cpu);
	timeout = msecs_to_jiffies(pfdi_wait_timeout_ms);
	worker_ctx = &per_cpu(pfdi_worker_ctx, cpu);

	/* Wait until any ongoing test has completed */
	mutex_lock(&cpu_info_ptr->pfdi_mutex);
	if (atomic_read(&cpu_info_ptr->run_inprogress)) {
		/* If the requested parameters match and a test is already running */
		if (are_params_equal(&payload->range,
					&(cpu_info_ptr->ongoing_run_range))) {
			mutex_unlock(&cpu_info_ptr->pfdi_mutex);
			return -EBUSY;
		}
		mutex_unlock(&cpu_info_ptr->pfdi_mutex);
		ret = wait_event_interruptible_timeout(
		cpu_info_ptr->pfdi_run_wait,
		atomic_read(&cpu_info_ptr->run_inprogress) == 0,
		timeout);
		if (ret <= 0) {
			if (ret == 0) {
				pr_err("Timeout while waiting for device on CPU %u\n",
					cpu);
				return -ETIME;
			}
			return ret;
		}
		mutex_lock(&cpu_info_ptr->pfdi_mutex);
	}

	atomic_set(&cpu_info_ptr->run_inprogress, 1);
	cpu_info_ptr->ongoing_run_range = payload->range;
	worker_ctx->payload = *payload;
	mutex_unlock(&cpu_info_ptr->pfdi_mutex);

	ret = PFDI_WORKER_CALL(cpu_id, pfdi_pe_run_exec_fn, timeout,
				worker_ctx->result);

	mutex_lock(&cpu_info_ptr->pfdi_mutex);
	/* If the firmware reported a fault, propagate the failed ID back */
	if (worker_ctx->result == PFDI_FAULT_FOUND)
		payload->ft_id = worker_ctx->payload.ft_id;
	atomic_set(&cpu_info_ptr->run_inprogress, 0);
	wake_up_all(&cpu_info_ptr->pfdi_run_wait);
	mutex_unlock(&cpu_info_ptr->pfdi_mutex);

	return pfdi_to_linux_errno(ret);
}

static int arm_pfdi_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc_dev = file->private_data;
	struct pfdi_per_cpu_info *cpu_info_ptr;
	struct pfdi_file_ctx *file_ctx;
	unsigned int open_cnt, current_cpu = smp_processor_id();
	unsigned int cpu;

	if (!misc_dev)
		return -ENODEV;

	for_each_possible_cpu(cpu) {
		if (misc_dev == &per_cpu(arm_pfdi_misc_device, cpu))
			break;
	}
	if (cpu >= nr_cpu_ids)
		return -ENODEV;

	if (cpu != current_cpu) {
		pr_err("CPU %u is not permitted to open the CPU %u PFDI device\n",
			current_cpu, cpu);

		return -EPERM;
	}

	file_ctx = kmalloc(sizeof(*file_ctx), GFP_KERNEL);
	if (!file_ctx)
		return -ENOMEM;

	cpu_info_ptr = per_cpu_ptr(&cpu_info, cpu);
	down_read(&cpu_info_ptr->lifecycle_lock);
	if (!cpu_info_ptr->online) {
		up_read(&cpu_info_ptr->lifecycle_lock);
		kfree(file_ctx);
		return -ENXIO;
	}

	open_cnt = atomic_inc_return(&cpu_info_ptr->open_count);
	if (open_cnt > pfdi_max_clients) {
		atomic_dec(&cpu_info_ptr->open_count);
		up_read(&cpu_info_ptr->lifecycle_lock);
		kfree(file_ctx);
		pr_warn("PFDI: too many openers (%u), rejecting\n", open_cnt);

		return -EMFILE;
	}

	file_ctx->cpu_id = cpu;
	file_ctx->generation = cpu_info_ptr->generation;
	file->private_data = file_ctx;
	up_read(&cpu_info_ptr->lifecycle_lock);

	return 0;
}

static long arm_pfdi_ioctl(struct file *file, unsigned int cmd,
				unsigned long arg)
{
	int err = 0;
	uint64_t lib_info, ft_id;
	struct pfd_test_payload payload;
	struct pfdi_smc_error force_error;
	struct pfdi_file_ctx *file_ctx = file->private_data;
	struct pfdi_per_cpu_info *cpu_info_ptr;
	unsigned int cpu;

	if (!file_ctx)
		return -ENODEV;

	cpu = file_ctx->cpu_id;
	cpu_info_ptr = per_cpu_ptr(&cpu_info, cpu);
	down_read(&cpu_info_ptr->lifecycle_lock);
	if (!cpu_info_ptr->online ||
	    file_ctx->generation != cpu_info_ptr->generation) {
		err = -ENXIO;
		goto out;
	}

	switch (cmd) {
	case IOCTL_PFDI_PE_TEST_ID:
		err = pfdi_pe_get_test_id(cpu, &lib_info);
		if (err == 0) {
			if (copy_to_user((void __user *)arg, &lib_info,
				   sizeof(lib_info))) {
				err = -EFAULT;
				pr_err("failed copy libinfo to user on cpu: %u\n", cpu);
				break;
			}
		}
		break;

	case IOCTL_PFDI_PE_TEST_PART_COUNT:
		err = pfdi_get_pe_test_count(cpu);
		break;

	case IOCTL_PFDI_PE_TEST_RUN:
		if (copy_from_user(&payload, (void __user *)arg,
				   sizeof(payload))) {
			err = -EFAULT;
			break;
		}
		err = pfdi_pe_test_run(cpu, &payload);
		if (err == -EFAULT) {
			if (copy_to_user((void __user *)arg, &payload,
					 sizeof(payload))) {
				err = -EFAULT;
				pr_err("failed copy test id to user on cpu: %u\n", cpu);
				break;
			}
		}
		break;

	case IOCTL_PFDI_PE_TEST_RESULT:
		err = pfdi_pe_get_oor_result(cpu, &ft_id);
		if (err == -EFAULT) {
			if (copy_to_user((void __user *)arg, &ft_id,
					 sizeof(ft_id))) {
				err = -EFAULT;
				pr_err("failed copy test id to user on cpu: %u\n", cpu);
				break;
			}
		}
		break;

	case IOCTL_PFDI_FW_CHECK:
		err = pfdi_pe_fw_check(cpu);
		break;

	case IOCTL_PFDI_FORCE_ERROR:
		if (copy_from_user(&force_error, (void __user *)arg,
				   sizeof(force_error))) {
			err = -EFAULT;
			break;
		}

		err = pfdi_pe_force_error(cpu, &force_error);
		break;

	default:
		err = -EINVAL;
		break;
	}

out:
	up_read(&cpu_info_ptr->lifecycle_lock);
	return err;
}

static int arm_pfdi_release(struct inode *inode, struct file *file)
{
	struct pfdi_file_ctx *file_ctx = file->private_data;

	if (file_ctx) {
		atomic_dec(&per_cpu(cpu_info, file_ctx->cpu_id).open_count);
		kfree(file_ctx);
		file->private_data = NULL;
	}

	return 0;
}

static const struct file_operations arm_pfdi_fops = {
	.owner = THIS_MODULE,
	.open = arm_pfdi_open,
	.release = arm_pfdi_release,
	.unlocked_ioctl = arm_pfdi_ioctl,
};

static char *arm_pfdi_devnode(unsigned int cpu)
{
	char *name = kasprintf(GFP_KERNEL, "cpu/%u/pfdi", cpu);

	if (!name)
		pr_err("kasprintf failed for cpu: %u\n", cpu);

	return name;
}

static void arm_pfdi_device_init(struct miscdevice *misc_dev, unsigned int cpu)
{
	misc_dev->minor = MISC_DYNAMIC_MINOR;
	misc_dev->name = arm_pfdi_devnode(cpu);
	misc_dev->fops = &arm_pfdi_fops;
	misc_dev->parent = NULL;
}

static int arm_pfdi_device_create(unsigned int cpu)
{
	int ret;
	struct miscdevice *misc_dev = &per_cpu(arm_pfdi_misc_device, cpu);
	struct pfdi_per_cpu_info *cpu_info_ptr = per_cpu_ptr(&cpu_info, cpu);
	struct pfdi_cpu_worker *worker_ctx = &per_cpu(pfdi_worker_ctx, cpu);

	down_write(&cpu_info_ptr->lifecycle_lock);

	memset(misc_dev, 0, sizeof(*misc_dev));
	arm_pfdi_device_init(misc_dev, cpu);

	if (!misc_dev->name) {
		pr_err("Failed to allocate device name for cpu: %u\n", cpu);
		ret = -ENOMEM;
		goto out_unlock;
	}

	init_waitqueue_head(&cpu_info_ptr->pfdi_run_wait);
	mutex_init(&cpu_info_ptr->pfdi_mutex);
	mutex_init(&worker_ctx->pfdi_worker_lock);
	atomic_set(&cpu_info_ptr->run_inprogress, 0);
	init_completion(&worker_ctx->done);

	per_cpu(pfdi_worker, cpu) =
		kthread_create_worker_on_cpu(cpu, 0, "pfdi_worker/%u");
	if (IS_ERR(per_cpu(pfdi_worker, cpu))) {
		ret = PTR_ERR(per_cpu(pfdi_worker, cpu));
		per_cpu(pfdi_worker, cpu) = NULL;
		goto out_destroy_mutexes;
	}

	ret = misc_register(misc_dev);
	if (ret) {
		pr_err("misc_register failed for cpu: %u\n", cpu);
		goto out_destroy_worker;
	}

	cpu_info_ptr->generation++;
	cpu_info_ptr->online = true;
	up_write(&cpu_info_ptr->lifecycle_lock);
	pr_debug("Created misc device for cpu: %u\n", cpu);

	return 0;

out_destroy_worker:
	kthread_destroy_worker(per_cpu(pfdi_worker, cpu));
	per_cpu(pfdi_worker, cpu) = NULL;
out_destroy_mutexes:
	mutex_destroy(&worker_ctx->pfdi_worker_lock);
	mutex_destroy(&cpu_info_ptr->pfdi_mutex);
	kfree(misc_dev->name);
	misc_dev->name = NULL;
out_unlock:
	up_write(&cpu_info_ptr->lifecycle_lock);
	return ret;
}

static int arm_pfdi_device_destroy(unsigned int cpu)
{
	struct miscdevice *misc_dev = &per_cpu(arm_pfdi_misc_device, cpu);
	struct pfdi_per_cpu_info *cpu_info_ptr = per_cpu_ptr(&cpu_info, cpu);

	/* Prevent new opens and wait for any active open callback to finish. */
	misc_deregister(misc_dev);

	/* Block new operations and wait for every in-flight IOCTL to finish. */
	down_write(&cpu_info_ptr->lifecycle_lock);
	cpu_info_ptr->online = false;
	if (per_cpu(pfdi_worker, cpu)) {
		kthread_flush_worker(per_cpu(pfdi_worker, cpu));
		kthread_destroy_worker(per_cpu(pfdi_worker, cpu));
		per_cpu(pfdi_worker, cpu) = NULL;
	}

	atomic_set(&cpu_info_ptr->run_inprogress, 0);
	mutex_destroy(&cpu_info_ptr->pfdi_mutex);
	mutex_destroy(&per_cpu(pfdi_worker_ctx, cpu).pfdi_worker_lock);
	kfree(misc_dev->name);
	misc_dev->name = NULL;
	up_write(&cpu_info_ptr->lifecycle_lock);
	pr_debug("Destroyed misc device for cpu: %u\n", cpu);

	return 0;
}

/* Validate that all PFDI v1.0 features are supported. */
static int pfdi_validate_features(void)
{
	int ret, i;

	for (i = 0; i < ARRAY_SIZE(pfdi_feature_map); i++) {
		ret = pfdi_smc_feature(i);
		if (ret == PFDI_NOT_SUPPORTED) {
			pr_err("PFDI feature SMC id 0x%x is not supported\n",
				pfdi_feature_map[i].smc_id);
			return ret;
		}
		pr_debug("PFDI feature SMC id 0x%x validated returned %d\n",
			 pfdi_feature_map[i].smc_id, ret);
	}

	return 0;
}

static int __init init_arm_pfdi(void)
{
	int cpu, state, ret;
	struct arm_smccc_res smc_ret;

	smc_ret = pfdi_smc_version();
	if ((int)smc_ret.a0 == PFDI_NOT_SUPPORTED)
		return (int)smc_ret.a0;

	/* Driver compliant with the PFDI v1.0 specification */
	if (smc_ret.a0 != PFDI_FW_VERSION(1, 0))
		return PFDI_NOT_SUPPORTED;

	ret = pfdi_validate_features();
	if (ret < 0) {
		pr_err("PFDI feature validation failed: %d\n", ret);
		return ret;
	}

	for_each_possible_cpu(cpu) {
		init_rwsem(&per_cpu(cpu_info, cpu).lifecycle_lock);
		atomic_set(&per_cpu(cpu_info, cpu).open_count, 0);
		per_cpu(cpu_info, cpu).generation = 0;
		per_cpu(cpu_info, cpu).online = false;
	}

	state = cpuhp_setup_state(
			CPUHP_AP_ONLINE_DYN, "pfdi/cpu:online",
			arm_pfdi_device_create,
			arm_pfdi_device_destroy);

	if (state < 0) {
		pr_err("Failed to register CPU hotplug state\n");
		return state;
	}
	pfdi_cpuhp_state = state;

	return 0;
}

static void __exit exit_arm_pfdi(void)
{
	if (pfdi_cpuhp_state)
		cpuhp_remove_state(pfdi_cpuhp_state);
}

module_init(init_arm_pfdi);
module_exit(exit_arm_pfdi);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Divin Raj <divin.raj@arm.com>");
MODULE_DESCRIPTION("Arm Platform Fault Detection Interface (PFDI) driver");
