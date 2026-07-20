// SPDX-License-Identifier: GPL-2.0-only

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/dma-fence.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/drm_accel.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_exec.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_utils.h>
#include <drm/npu_v01_accel.h>

#define NPU_V01_REG_DEVICE_ID		0x0000
#define NPU_V01_REG_CAP0		0x0004
#define NPU_V01_REG_CAP1		0x0008
#define NPU_V01_REG_CONTROL		0x0010
#define NPU_V01_REG_STATUS		0x0014
#define NPU_V01_REG_KERNEL_IOVA_LO	0x0020
#define NPU_V01_REG_KERNEL_IOVA_HI	0x0024
#define NPU_V01_REG_KERNEL_BYTES		0x0028
#define NPU_V01_REG_CONTEXT_IOVA_LO	0x0030
#define NPU_V01_REG_CONTEXT_IOVA_HI	0x0034
#define NPU_V01_REG_HART_MASK		0x0038
#define NPU_V01_REG_DOORBELL		0x0040
#define NPU_V01_REG_IRQ_STATUS		0x0050
#define NPU_V01_REG_IRQ_MASK		0x0054
#define NPU_V01_REG_FAULT_CODE		0x0060
#define NPU_V01_REG_FAULT_IOVA_LO	0x0068
#define NPU_V01_REG_FAULT_IOVA_HI	0x006c
#define NPU_V01_REG_PERF_CYCLES_LO	0x0100
#define NPU_V01_REG_PERF_DMA_BYTES_LO	0x0108
#define NPU_V01_REG_PERF_IME_OPS_LO	0x0110
#define NPU_V01_REG_PERF_STALLS_LO	0x0118

#define NPU_V01_DEVICE_ID		0x00010001
#define NPU_V01_CONTROL_ENABLE		BIT(0)
#define NPU_V01_CONTROL_RESET		BIT(1)
#define NPU_V01_CONTROL_ABORT		BIT(2)
#define NPU_V01_STATUS_BUSY		BIT(1)
#define NPU_V01_STATUS_DONE		BIT(2)
#define NPU_V01_STATUS_FAULT		BIT(3)
#define NPU_V01_IRQ_DONE		BIT(0)
#define NPU_V01_IRQ_FAULT		BIT(1)
#define NPU_V01_IRQ_ALL			(NPU_V01_IRQ_DONE | NPU_V01_IRQ_FAULT)
#define NPU_V01_HART_MASK		GENMASK(1, 0)
#define NPU_V01_MAX_BO_BYTES		SZ_64M
#define NPU_V01_MAX_TOTAL_BO_BYTES	SZ_256M
#define NPU_V01_JOB_TIMEOUT_MS		5000

struct npu_v01_device;

struct npu_v01_binding_desc {
	__le64 iova;
	__le32 bytes;
	__le32 flags;
};

struct npu_v01_launch_context {
	__le16 abi_major;
	__le16 abi_minor;
	__le16 binding_count;
	__le16 scalar_count;
	__le64 bindings_iova;
	__le64 scalars_iova;
	__le32 workgroup_x;
	__le32 workgroup_y;
	__le32 workgroup_z;
	__le32 flags;
};

struct npu_v01_job {
	struct npu_v01_device *npu;
	struct delayed_work timeout_work;
	struct drm_gem_object *package;
	struct drm_gem_object **bindings;
	u32 binding_count;
	struct dma_fence *fence;
	void *metadata;
	dma_addr_t metadata_dma;
	size_t metadata_bytes;
	bool complete;
	int error;
	u32 status;
	u32 fault_code;
	u64 fault_iova;
	u64 perf_cycles;
	u64 perf_dma_bytes;
	u64 perf_ime_ops;
	u64 perf_stalls;
};

struct npu_v01_file {
	/* Serializes this file's submit and wait operations. */
	struct mutex lock;
	struct npu_v01_job *job;
};

struct npu_v01_gem_object {
	struct drm_gem_dma_object base;
	bool accounted;
};

struct npu_v01_device {
	struct drm_device drm;
	void __iomem *regs;
	/* Serializes hardware programming and teardown. */
	struct mutex job_lock;
	/* Protects the active job and completion data shared with the IRQ. */
	spinlock_t state_lock;
	wait_queue_head_t job_wait;
	struct npu_v01_job *current_job;
	atomic64_t bo_bytes;
	u64 fence_context;
	u64 fence_seqno;
	bool removing;
};

static inline struct npu_v01_device *to_npu_v01(struct drm_device *drm)
{
	return container_of(drm, struct npu_v01_device, drm);
}

static inline struct npu_v01_gem_object *
to_npu_v01_gem_object(struct drm_gem_object *obj)
{
	return container_of(to_drm_gem_dma_obj(obj),
			    struct npu_v01_gem_object, base);
}

static void npu_v01_gem_free(struct drm_gem_object *obj)
{
	struct npu_v01_gem_object *npu_obj = to_npu_v01_gem_object(obj);
	struct npu_v01_device *npu = to_npu_v01(obj->dev);

	if (npu_obj->accounted)
		atomic64_sub(obj->size, &npu->bo_bytes);

	drm_gem_dma_free(&npu_obj->base);
}

static const char *npu_v01_fence_get_driver_name(struct dma_fence *fence)
{
	return "npu-v01";
}

static const char *npu_v01_fence_get_timeline_name(struct dma_fence *fence)
{
	return "npu-v01-hardware";
}

static const struct dma_fence_ops npu_v01_fence_ops = {
	.get_driver_name = npu_v01_fence_get_driver_name,
	.get_timeline_name = npu_v01_fence_get_timeline_name,
};

static void npu_v01_job_signal(struct npu_v01_job *job, int error)
{
	if (error)
		dma_fence_set_error(job->fence, error);
	dma_fence_signal(job->fence);
}

static const struct drm_gem_object_funcs npu_v01_gem_funcs = {
	.free = npu_v01_gem_free,
	.print_info = drm_gem_dma_object_print_info,
	.get_sg_table = drm_gem_dma_object_get_sg_table,
	.vmap = drm_gem_dma_object_vmap,
	.mmap = drm_gem_dma_object_mmap,
	.vm_ops = &drm_gem_dma_vm_ops,
};

static struct drm_gem_object *
npu_v01_gem_create_object(struct drm_device *drm, size_t size)
{
	struct npu_v01_gem_object *npu_obj;

	npu_obj = kzalloc_obj(*npu_obj);
	if (!npu_obj)
		return ERR_PTR(-ENOMEM);

	npu_obj->base.base.funcs = &npu_v01_gem_funcs;
	return &npu_obj->base.base;
}

static u64 npu_v01_readq(struct npu_v01_device *npu, u32 offset)
{
	u32 low = readl(npu->regs + offset);
	u32 high = readl(npu->regs + offset + sizeof(u32));

	return low | (u64)high << 32;
}

static void npu_v01_writeq(struct npu_v01_device *npu, u32 offset, u64 value)
{
	writel(lower_32_bits(value), npu->regs + offset);
	writel(upper_32_bits(value), npu->regs + offset + sizeof(u32));
}

static void npu_v01_job_free(struct npu_v01_device *npu,
			     struct npu_v01_job *job)
{
	u32 i;

	if (!job)
		return;
	cancel_delayed_work_sync(&job->timeout_work);

	if (job->metadata)
		dma_free_coherent(npu->drm.dev, job->metadata_bytes,
				  job->metadata, job->metadata_dma);

	for (i = 0; i < job->binding_count; i++) {
		if (job->bindings[i])
			drm_gem_object_put(job->bindings[i]);
	}

	if (job->package)
		drm_gem_object_put(job->package);
	dma_fence_put(job->fence);
	kfree(job->bindings);
	kfree(job);
}

static void npu_v01_job_timeout(struct work_struct *work)
{
	struct npu_v01_job *job =
		container_of(to_delayed_work(work), struct npu_v01_job,
			     timeout_work);
	struct npu_v01_device *npu = job->npu;
	unsigned long flags;
	bool fence_cookie;
	bool timed_out = false;

	fence_cookie = dma_fence_begin_signalling();
	mutex_lock(&npu->job_lock);
	spin_lock_irqsave(&npu->state_lock, flags);
	if (npu->current_job == job) {
		npu->current_job = NULL;
		timed_out = true;
	}
	spin_unlock_irqrestore(&npu->state_lock, flags);

	if (timed_out) {
		writel(0, npu->regs + NPU_V01_REG_IRQ_MASK);
		writel(NPU_V01_CONTROL_RESET, npu->regs + NPU_V01_REG_CONTROL);
		writel(NPU_V01_IRQ_ALL, npu->regs + NPU_V01_REG_IRQ_STATUS);

		spin_lock_irqsave(&npu->state_lock, flags);
		job->error = -ETIMEDOUT;
		npu_v01_job_signal(job, -ETIME);
		WRITE_ONCE(job->complete, true);
		spin_unlock_irqrestore(&npu->state_lock, flags);
	}
	mutex_unlock(&npu->job_lock);

	if (timed_out)
		wake_up_all(&npu->job_wait);
	dma_fence_end_signalling(fence_cookie);
}

static irqreturn_t npu_v01_irq(int irq, void *data)
{
	struct npu_v01_device *npu = data;
	struct npu_v01_job *job;
	unsigned long flags;
	u32 pending, status;
	bool fence_cookie;
	bool wake = false;

	pending = readl(npu->regs + NPU_V01_REG_IRQ_STATUS) & NPU_V01_IRQ_ALL;
	if (!pending)
		return IRQ_NONE;

	writel(pending, npu->regs + NPU_V01_REG_IRQ_STATUS);
	status = readl(npu->regs + NPU_V01_REG_STATUS);

	fence_cookie = dma_fence_begin_signalling();
	spin_lock_irqsave(&npu->state_lock, flags);
	job = npu->current_job;
	if (job && !(status & NPU_V01_STATUS_BUSY) &&
	    (status & (NPU_V01_STATUS_DONE | NPU_V01_STATUS_FAULT))) {
		job->status = status;
		job->fault_code = readl(npu->regs + NPU_V01_REG_FAULT_CODE);
		job->fault_iova = npu_v01_readq(npu, NPU_V01_REG_FAULT_IOVA_LO);
		job->perf_cycles = npu_v01_readq(npu, NPU_V01_REG_PERF_CYCLES_LO);
		job->perf_dma_bytes = npu_v01_readq(npu, NPU_V01_REG_PERF_DMA_BYTES_LO);
		job->perf_ime_ops = npu_v01_readq(npu, NPU_V01_REG_PERF_IME_OPS_LO);
		job->perf_stalls = npu_v01_readq(npu, NPU_V01_REG_PERF_STALLS_LO);
		dma_rmb();
		job->error = 0;
		npu_v01_job_signal(job,
				   status & NPU_V01_STATUS_FAULT ? -EIO : 0);
		WRITE_ONCE(job->complete, true);
		npu->current_job = NULL;
		wake = true;
	}
	spin_unlock_irqrestore(&npu->state_lock, flags);

	if (wake)
		wake_up_all(&npu->job_wait);
	dma_fence_end_signalling(fence_cookie);

	return IRQ_HANDLED;
}

static int npu_v01_ioctl_query_caps(struct drm_device *drm, void *data,
				    struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct drm_npu_v01_query_caps *args = data;
	int cookie;

	if (!drm_dev_enter(drm, &cookie))
		return -ENODEV;
	if (READ_ONCE(npu->removing)) {
		drm_dev_exit(cookie);
		return -ENODEV;
	}

	args->uapi_version = DRM_NPU_V01_UAPI_VERSION;
	args->device_id = readl(npu->regs + NPU_V01_REG_DEVICE_ID);
	args->cap0 = readl(npu->regs + NPU_V01_REG_CAP0);
	args->cap1 = readl(npu->regs + NPU_V01_REG_CAP1);
	drm_dev_exit(cookie);

	return 0;
}

static int npu_v01_ioctl_bo_create(struct drm_device *drm, void *data,
				   struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct drm_npu_v01_bo_create *args = data;
	struct npu_v01_gem_object *npu_obj;
	struct drm_gem_dma_object *dma_obj;
	struct drm_gem_object *obj;
	s64 total;
	int cookie, ret;

	if (!args->size || args->size > NPU_V01_MAX_BO_BYTES || args->flags)
		return -EINVAL;

	if (!drm_dev_enter(drm, &cookie))
		return -ENODEV;
	if (READ_ONCE(npu->removing)) {
		ret = -ENODEV;
		goto out_dev_exit;
	}

	dma_obj = drm_gem_dma_create(drm, args->size);
	if (IS_ERR(dma_obj)) {
		ret = PTR_ERR(dma_obj);
		goto out_dev_exit;
	}

	obj = &dma_obj->base;
	total = atomic64_add_return(obj->size, &npu->bo_bytes);
	if (total > NPU_V01_MAX_TOTAL_BO_BYTES) {
		atomic64_sub(obj->size, &npu->bo_bytes);
		ret = -ENOSPC;
		goto out_put_object;
	}
	npu_obj = to_npu_v01_gem_object(obj);
	npu_obj->accounted = true;

	ret = drm_gem_handle_create(file, obj, &args->handle);
	if (!ret) {
		args->size = obj->size;
		args->mmap_offset = drm_vma_node_offset_addr(&obj->vma_node);
	}

out_put_object:
	drm_gem_object_put(obj);

out_dev_exit:
	drm_dev_exit(cookie);
	return ret;
}

static int npu_v01_ioctl_submit(struct drm_device *drm, void *data,
				struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct npu_v01_file *npu_file = file->driver_priv;
	struct drm_npu_v01_submit *args = data;
	struct npu_v01_launch_context *context;
	struct npu_v01_binding_desc *descs;
	struct drm_gem_dma_object *dma_obj;
	struct drm_gem_object *obj;
	struct npu_v01_job *job = NULL;
	struct dma_fence *raw_fence = NULL;
	struct drm_exec exec;
	const u32 __user *user_handles =
		u64_to_user_ptr(args->binding_handles);
	unsigned long flags;
	long wait_ret;
	u32 *handles = NULL;
	u32 i;
	bool fence_cookie;
	int cookie, ret = 0;

	if (!args->binding_count ||
	    args->binding_count > DRM_NPU_V01_MAX_BINDINGS ||
	    args->package_bytes < DRM_NPU_V01_PACKAGE_HEADER_BYTES ||
	    args->package_bytes > DRM_NPU_V01_MAX_PACKAGE_BYTES ||
	    !args->hart_mask || (args->hart_mask & ~NPU_V01_HART_MASK) ||
	    args->flags || args->pad)
		return -EINVAL;

	mutex_lock(&npu_file->lock);
	if (READ_ONCE(npu->removing) || drm_dev_is_unplugged(drm)) {
		ret = -ENODEV;
		goto out_unlock_file;
	} else if (npu_file->job) {
		ret = -EBUSY;
		goto out_unlock_file;
	}

	job = kzalloc_obj(*job);
	if (!job) {
		ret = -ENOMEM;
		goto out_unlock_file;
	}
	job->npu = npu;
	INIT_DELAYED_WORK(&job->timeout_work, npu_v01_job_timeout);

	handles = memdup_array_user(user_handles, args->binding_count,
				    sizeof(*handles));
	if (IS_ERR(handles)) {
		ret = PTR_ERR(handles);
		handles = NULL;
		goto out_free_job;
	}

	job->bindings = kcalloc(args->binding_count, sizeof(*job->bindings),
				GFP_KERNEL);
	if (!job->bindings) {
		ret = -ENOMEM;
		goto out_free_handles;
	}
	job->binding_count = args->binding_count;

	job->package = drm_gem_object_lookup(file, args->package_handle);
	if (!job->package) {
		ret = -ENOENT;
		goto out_free_handles;
	}
	if (args->package_bytes > job->package->size) {
		ret = -EINVAL;
		goto out_free_handles;
	}

	for (i = 0; i < args->binding_count; i++) {
		job->bindings[i] = drm_gem_object_lookup(file, handles[i]);
		if (!job->bindings[i]) {
			ret = -ENOENT;
			goto out_free_handles;
		}
		if (job->bindings[i]->size > U32_MAX) {
			ret = -E2BIG;
			goto out_free_handles;
		}
	}

	if (!drm_dev_enter(drm, &cookie)) {
		ret = -ENODEV;
		goto out_free_handles;
	}
	if (READ_ONCE(npu->removing)) {
		ret = -ENODEV;
		drm_dev_exit(cookie);
		goto out_free_handles;
	}

	job->metadata_bytes = PAGE_ALIGN(sizeof(*context) +
					 args->binding_count * sizeof(*descs));
	job->metadata = dma_alloc_coherent(drm->dev, job->metadata_bytes,
					   &job->metadata_dma, GFP_KERNEL);
	drm_dev_exit(cookie);
	if (!job->metadata) {
		ret = -ENOMEM;
		goto out_free_handles;
	}
	memset(job->metadata, 0, job->metadata_bytes);
	context = job->metadata;
	descs = job->metadata + sizeof(*context);

	for (i = 0; i < args->binding_count; i++) {
		dma_obj = to_drm_gem_dma_obj(job->bindings[i]);
		descs[i].iova = cpu_to_le64(dma_obj->dma_addr);
		descs[i].bytes = cpu_to_le32(job->bindings[i]->size);
	}

	context->abi_major = cpu_to_le16(DRM_NPU_V01_PACKAGE_ABI_MAJOR);
	context->binding_count = cpu_to_le16(args->binding_count);
	context->bindings_iova = cpu_to_le64(job->metadata_dma +
							 sizeof(*context));
	context->workgroup_x = cpu_to_le32(1);
	context->workgroup_y = cpu_to_le32(1);
	context->workgroup_z = cpu_to_le32(1);

	raw_fence = kzalloc_obj(*raw_fence);
	if (!raw_fence) {
		ret = -ENOMEM;
		goto out_free_handles;
	}

	drm_exec_init(&exec,
		      DRM_EXEC_INTERRUPTIBLE_WAIT | DRM_EXEC_IGNORE_DUPLICATES,
		      args->binding_count + 1);
	drm_exec_until_all_locked(&exec) {
		ret = drm_exec_lock_obj(&exec, job->package);
		drm_exec_retry_on_contention(&exec);
		if (ret)
			goto out_exec_fini;

		for (i = 0; i < job->binding_count; i++) {
			ret = drm_exec_lock_obj(&exec, job->bindings[i]);
			drm_exec_retry_on_contention(&exec);
			if (ret)
				goto out_exec_fini;
		}
	}

	drm_exec_for_each_locked_object(&exec, obj) {
		wait_ret = dma_resv_wait_timeout(obj->resv,
						 dma_resv_usage_rw(true), true,
						 MAX_SCHEDULE_TIMEOUT);
		if (wait_ret < 0) {
			ret = wait_ret;
			goto out_exec_fini;
		}
		if (!wait_ret) {
			ret = -ETIME;
			goto out_exec_fini;
		}
	}

	drm_exec_for_each_locked_object(&exec, obj) {
		ret = dma_resv_reserve_fences(obj->resv, 1);
		if (ret)
			goto out_exec_fini;
	}

	if (!drm_dev_enter(drm, &cookie)) {
		ret = -ENODEV;
		goto out_exec_fini;
	}
	mutex_lock(&npu->job_lock);
	spin_lock_irqsave(&npu->state_lock, flags);
	if (npu->removing)
		ret = -ENODEV;
	else if (npu->current_job)
		ret = -EBUSY;
	spin_unlock_irqrestore(&npu->state_lock, flags);
	if (ret)
		goto out_unlock_job;

	dma_fence_init64(raw_fence, &npu_v01_fence_ops, NULL,
			 npu->fence_context, ++npu->fence_seqno);
	job->fence = raw_fence;
	raw_fence = NULL;

	writel(0, npu->regs + NPU_V01_REG_IRQ_MASK);
	writel(NPU_V01_CONTROL_RESET, npu->regs + NPU_V01_REG_CONTROL);
	writel(NPU_V01_IRQ_ALL, npu->regs + NPU_V01_REG_IRQ_STATUS);
	writel(NPU_V01_CONTROL_ENABLE, npu->regs + NPU_V01_REG_CONTROL);

	dma_obj = to_drm_gem_dma_obj(job->package);
	npu_v01_writeq(npu, NPU_V01_REG_KERNEL_IOVA_LO, dma_obj->dma_addr);
	writel(args->package_bytes, npu->regs + NPU_V01_REG_KERNEL_BYTES);
	npu_v01_writeq(npu, NPU_V01_REG_CONTEXT_IOVA_LO, job->metadata_dma);
	writel(args->hart_mask, npu->regs + NPU_V01_REG_HART_MASK);

	npu_file->job = job;
	spin_lock_irqsave(&npu->state_lock, flags);
	npu->current_job = job;
	spin_unlock_irqrestore(&npu->state_lock, flags);

	fence_cookie = dma_fence_begin_signalling();
	drm_exec_for_each_locked_object(&exec, obj)
		dma_resv_add_fence(obj->resv, job->fence, DMA_RESV_USAGE_WRITE);
	schedule_delayed_work(&job->timeout_work,
			      msecs_to_jiffies(NPU_V01_JOB_TIMEOUT_MS));
	dma_wmb();
	writel(NPU_V01_IRQ_ALL, npu->regs + NPU_V01_REG_IRQ_MASK);
	writel(1, npu->regs + NPU_V01_REG_DOORBELL);
	dma_fence_end_signalling(fence_cookie);
	job = NULL;

out_unlock_job:
	mutex_unlock(&npu->job_lock);
	drm_dev_exit(cookie);
out_exec_fini:
	drm_exec_fini(&exec);
	kfree(raw_fence);
out_free_handles:
	kfree(handles);
out_free_job:
	npu_v01_job_free(npu, job);
out_unlock_file:
	mutex_unlock(&npu_file->lock);
	return ret;
}

static int npu_v01_ioctl_wait(struct drm_device *drm, void *data,
			      struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct npu_v01_file *npu_file = file->driver_priv;
	struct drm_npu_v01_wait *args = data;
	struct npu_v01_job *job;
	unsigned long flags;
	signed long timeout, wait_ret;
	bool consume = false;
	int cookie, ret = 0;

	if (args->timeout_ns < -1 || args->flags || args->pad)
		return -EINVAL;

	mutex_lock(&npu_file->lock);
	if (!drm_dev_enter(drm, &cookie)) {
		mutex_unlock(&npu_file->lock);
		return -ENODEV;
	}
	if (READ_ONCE(npu->removing)) {
		ret = -ENODEV;
		goto out_unlock_file;
	}

	job = npu_file->job;
	if (!job) {
		ret = -EINVAL;
		goto out_unlock_file;
	}

	if (!READ_ONCE(job->complete)) {
		if (args->timeout_ns == -1) {
			ret = wait_event_interruptible(npu->job_wait,
						       READ_ONCE(job->complete));
		} else {
			timeout = drm_timeout_abs_to_jiffies(args->timeout_ns);
			wait_ret = wait_event_interruptible_timeout(npu->job_wait,
								    READ_ONCE(job->complete),
								    timeout);
			if (wait_ret < 0)
				ret = wait_ret;
			else if (!wait_ret)
				ret = -ETIME;
		}
		if (ret)
			goto out_unlock_file;
	}

	spin_lock_irqsave(&npu->state_lock, flags);
	ret = job->error;
	if (!ret) {
		args->status = job->status;
		args->fault_code = job->fault_code;
		args->fault_iova = job->fault_iova;
		args->perf_cycles = job->perf_cycles;
		args->perf_dma_bytes = job->perf_dma_bytes;
		args->perf_ime_ops = job->perf_ime_ops;
		args->perf_stalls = job->perf_stalls;
	}
	spin_unlock_irqrestore(&npu->state_lock, flags);

	npu_file->job = NULL;
	consume = true;

out_unlock_file:
	mutex_unlock(&npu_file->lock);
	if (consume)
		npu_v01_job_free(npu, job);
	drm_dev_exit(cookie);
	return ret;
}

static int npu_v01_open(struct drm_device *drm, struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct npu_v01_file *npu_file;
	int cookie, ret = 0;

	if (!drm_dev_enter(drm, &cookie))
		return -ENODEV;
	if (READ_ONCE(npu->removing)) {
		ret = -ENODEV;
		goto out_dev_exit;
	}

	npu_file = kzalloc_obj(*npu_file);
	if (!npu_file) {
		ret = -ENOMEM;
		goto out_dev_exit;
	}

	mutex_init(&npu_file->lock);
	file->driver_priv = npu_file;

out_dev_exit:
	drm_dev_exit(cookie);
	return ret;
}

static void npu_v01_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct npu_v01_file *npu_file = file->driver_priv;
	struct npu_v01_job *job;
	unsigned long flags;
	bool fence_cookie;
	bool reset = false;

	fence_cookie = dma_fence_begin_signalling();
	mutex_lock(&npu_file->lock);
	job = npu_file->job;
	if (job) {
		mutex_lock(&npu->job_lock);
		spin_lock_irqsave(&npu->state_lock, flags);
		if (npu->current_job == job) {
			npu->current_job = NULL;
			reset = true;
		}
		spin_unlock_irqrestore(&npu->state_lock, flags);

		if (reset) {
			writel(0, npu->regs + NPU_V01_REG_IRQ_MASK);
			writel(NPU_V01_CONTROL_RESET,
			       npu->regs + NPU_V01_REG_CONTROL);
			writel(NPU_V01_IRQ_ALL,
			       npu->regs + NPU_V01_REG_IRQ_STATUS);

			spin_lock_irqsave(&npu->state_lock, flags);
			job->error = -ECANCELED;
			npu_v01_job_signal(job, -ECANCELED);
			WRITE_ONCE(job->complete, true);
			spin_unlock_irqrestore(&npu->state_lock, flags);
		}
		mutex_unlock(&npu->job_lock);
	}
	npu_file->job = NULL;
	mutex_unlock(&npu_file->lock);
	dma_fence_end_signalling(fence_cookie);

	npu_v01_job_free(npu, job);
	mutex_destroy(&npu_file->lock);
	kfree(npu_file);
}

static const struct drm_ioctl_desc npu_v01_ioctls[] = {
	DRM_IOCTL_DEF_DRV(NPU_V01_QUERY_CAPS, npu_v01_ioctl_query_caps, 0),
	DRM_IOCTL_DEF_DRV(NPU_V01_BO_CREATE, npu_v01_ioctl_bo_create, 0),
	DRM_IOCTL_DEF_DRV(NPU_V01_SUBMIT, npu_v01_ioctl_submit, 0),
	DRM_IOCTL_DEF_DRV(NPU_V01_WAIT, npu_v01_ioctl_wait, 0),
};

DEFINE_DRM_ACCEL_FOPS(npu_v01_fops);

static const struct drm_driver npu_v01_drm_driver = {
	.driver_features = DRIVER_COMPUTE_ACCEL | DRIVER_GEM,
	.open = npu_v01_open,
	.postclose = npu_v01_postclose,
	.gem_create_object = npu_v01_gem_create_object,
	.gem_prime_import_sg_table = drm_gem_dma_prime_import_sg_table,
	.ioctls = npu_v01_ioctls,
	.num_ioctls = ARRAY_SIZE(npu_v01_ioctls),
	.fops = &npu_v01_fops,
	.name = "npu-v01",
	.desc = "NPU v0.1 functional accelerator",
	.major = 1,
	.minor = 0,
};

static int npu_v01_probe(struct platform_device *pdev)
{
	struct npu_v01_device *npu;
	int irq, ret;

	npu = devm_drm_dev_alloc(&pdev->dev, &npu_v01_drm_driver,
				 struct npu_v01_device, drm);
	if (IS_ERR(npu))
		return PTR_ERR(npu);

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(44));
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to set 44-bit DMA mask\n");

	npu->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(npu->regs))
		return PTR_ERR(npu->regs);

	mutex_init(&npu->job_lock);
	spin_lock_init(&npu->state_lock);
	init_waitqueue_head(&npu->job_wait);
	atomic64_set(&npu->bo_bytes, 0);
	npu->fence_context = dma_fence_context_alloc(1);
	platform_set_drvdata(pdev, npu);

	irq = platform_get_irq_byname(pdev, "completion");
	if (irq < 0)
		return irq;
	ret = devm_request_irq(&pdev->dev, irq, npu_v01_irq, 0,
			       "npu-v01-completion", npu);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to request completion IRQ\n");

	irq = platform_get_irq_byname(pdev, "fault");
	if (irq < 0)
		return irq;
	ret = devm_request_irq(&pdev->dev, irq, npu_v01_irq, 0,
			       "npu-v01-fault", npu);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to request fault IRQ\n");

	if (readl(npu->regs + NPU_V01_REG_DEVICE_ID) != NPU_V01_DEVICE_ID)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "unexpected device ID\n");

	writel(NPU_V01_CONTROL_RESET, npu->regs + NPU_V01_REG_CONTROL);
	ret = drm_dev_register(&npu->drm, 0);
	if (ret)
		return ret;

	dev_info(&pdev->dev, "registered DRM accelerator\n");
	return 0;
}

static void npu_v01_remove(struct platform_device *pdev)
{
	struct npu_v01_device *npu = platform_get_drvdata(pdev);
	struct npu_v01_job *job;
	unsigned long flags;
	bool fence_cookie;

	fence_cookie = dma_fence_begin_signalling();
	mutex_lock(&npu->job_lock);
	spin_lock_irqsave(&npu->state_lock, flags);
	WRITE_ONCE(npu->removing, true);
	job = npu->current_job;
	npu->current_job = NULL;
	spin_unlock_irqrestore(&npu->state_lock, flags);
	writel(0, npu->regs + NPU_V01_REG_IRQ_MASK);
	writel(NPU_V01_CONTROL_RESET, npu->regs + NPU_V01_REG_CONTROL);
	writel(NPU_V01_IRQ_ALL, npu->regs + NPU_V01_REG_IRQ_STATUS);

	if (job) {
		spin_lock_irqsave(&npu->state_lock, flags);
		job->error = -ENODEV;
		npu_v01_job_signal(job, -ENODEV);
		WRITE_ONCE(job->complete, true);
		spin_unlock_irqrestore(&npu->state_lock, flags);
	}
	mutex_unlock(&npu->job_lock);

	wake_up_all(&npu->job_wait);
	dma_fence_end_signalling(fence_cookie);
	drm_dev_unplug(&npu->drm);
}

static const struct of_device_id npu_v01_of_match[] = {
	{ .compatible = "qemu,npu-v0.1" },
	{}
};
MODULE_DEVICE_TABLE(of, npu_v01_of_match);

static struct platform_driver npu_v01_platform_driver = {
	.probe = npu_v01_probe,
	.remove = npu_v01_remove,
	.driver = {
		.name = "npu-v01",
		.of_match_table = npu_v01_of_match,
	},
};
module_platform_driver(npu_v01_platform_driver);

MODULE_DESCRIPTION("DRM accelerator driver for the NPU v0.1 prototype");
MODULE_LICENSE("GPL");
