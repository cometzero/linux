// SPDX-License-Identifier: GPL-2.0-only

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-resv.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/iommu.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/refcount.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include <drm/drm_accel.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_exec.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_prime.h>
#include <drm/drm_syncobj.h>
#include <drm/gpu_scheduler.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_timeout.h>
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
#define NPU_V01_MAX_IMPORTED_BYTES	SZ_256M
#define NPU_V01_MAX_PENDING_JOBS	64
#define NPU_V01_JOB_TIMEOUT_MS		5000
#define NPU_V01_CONTEXT_ABI_MAJOR	2
#define NPU_V01_CONTEXT_ABI_MINOR	0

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

struct npu_v01_result {
	refcount_t refcount;
	wait_queue_head_t wait;
	struct dma_fence *input_fence;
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

struct npu_v01_job_binding {
	struct drm_gem_object *obj;
	dma_addr_t iova;
	u64 offset;
	u64 size;
	u32 flags;
	struct sg_table *sgt;
};

struct npu_v01_job {
	struct drm_sched_job sched_job;
	struct npu_v01_device *npu;
	struct npu_v01_result *result;
	struct drm_gem_object *package;
	struct npu_v01_job_binding *bindings;
	u32 binding_count;
	u32 package_bytes;
	u32 hart_mask;
	void *package_snapshot;
	dma_addr_t package_dma;
	void *metadata;
	dma_addr_t metadata_dma;
	size_t metadata_bytes;
	struct dma_fence *hw_fence;
	bool device_owned;
	bool sched_initialized;
	bool job_accounted;
};

struct npu_v01_file {
	/* Serializes this file's submit and wait operations. */
	struct mutex lock;
	struct list_head node;
	struct drm_sched_entity sched_entity;
	struct npu_v01_result *result;
	bool entity_initialized;
};

struct npu_v01_dependency_fence {
	struct dma_fence base;
	/* Protects signaling between the source callback and cancellation. */
	spinlock_t lock;
	struct dma_fence *source;
	struct dma_fence_cb cb;
};

struct npu_v01_gem_object {
	struct drm_gem_shmem_object base;
	bool local_accounted;
	bool import_accounted;
};

struct npu_v01_device {
	struct drm_device drm;
	void __iomem *regs;
	/* Serializes hardware, IRQ completion, and DMA ownership transitions. */
	struct mutex job_lock;
	/* Protects hardware fence state, which can outlive its submitting job. */
	spinlock_t fence_lock;
	/* Serializes the open file list and entity teardown. */
	struct mutex files_lock;
	struct list_head files;
	struct npu_v01_job *current_job;
	atomic64_t bo_bytes;
	atomic64_t imported_bytes;
	atomic_t pending_jobs;
	wait_queue_head_t job_wait;
	struct drm_gpu_scheduler scheduler;
	u64 fence_context;
	u64 dependency_context;
	atomic64_t fence_seqno;
	atomic64_t dependency_seqno;
	bool removing;
};

static inline struct npu_v01_device *to_npu_v01(struct drm_device *drm)
{
	return container_of(drm, struct npu_v01_device, drm);
}

static inline struct npu_v01_gem_object *
to_npu_v01_gem_object(struct drm_gem_object *obj)
{
	return container_of(to_drm_gem_shmem_obj(obj),
			    struct npu_v01_gem_object, base);
}

static inline struct npu_v01_job *to_npu_v01_job(struct drm_sched_job *job)
{
	return container_of(job, struct npu_v01_job, sched_job);
}

static struct npu_v01_result *npu_v01_result_get(struct npu_v01_result *result)
{
	refcount_inc(&result->refcount);
	return result;
}

static void npu_v01_result_put(struct npu_v01_result *result)
{
	if (result && refcount_dec_and_test(&result->refcount)) {
		dma_fence_put(result->input_fence);
		kfree(result);
	}
}

static void npu_v01_gem_free(struct drm_gem_object *obj)
{
	struct npu_v01_gem_object *npu_obj = to_npu_v01_gem_object(obj);
	struct npu_v01_device *npu = to_npu_v01(obj->dev);

	if (npu_obj->local_accounted)
		atomic64_sub(obj->size, &npu->bo_bytes);
	if (npu_obj->import_accounted)
		atomic64_sub(obj->size, &npu->imported_bytes);

	drm_gem_shmem_free(&npu_obj->base);
}

static const char *npu_v01_fence_get_driver_name(struct dma_fence *fence)
{
	return "npu-v01";
}

static const char *npu_v01_fence_get_timeline_name(struct dma_fence *fence)
{
	return "npu-v01-hardware";
}

static void npu_v01_fence_release(struct dma_fence *fence)
{
	kfree(fence);
}

static const struct dma_fence_ops npu_v01_fence_ops = {
	.get_driver_name = npu_v01_fence_get_driver_name,
	.get_timeline_name = npu_v01_fence_get_timeline_name,
	.release = npu_v01_fence_release,
};

static const char *npu_v01_dependency_get_timeline_name(struct dma_fence *fence)
{
	return "npu-v01-dependency";
}

static void npu_v01_dependency_release(struct dma_fence *fence)
{
	struct npu_v01_dependency_fence *dependency =
		container_of(fence, struct npu_v01_dependency_fence, base);

	dma_fence_put(dependency->source);
	kfree(dependency);
}

static const struct dma_fence_ops npu_v01_dependency_ops = {
	.get_driver_name = npu_v01_fence_get_driver_name,
	.get_timeline_name = npu_v01_dependency_get_timeline_name,
	.release = npu_v01_dependency_release,
};

static void npu_v01_dependency_signal(struct npu_v01_dependency_fence *dependency,
				      int error)
{
	unsigned long flags;

	spin_lock_irqsave(&dependency->lock, flags);
	if (!dma_fence_test_signaled_flag(&dependency->base)) {
		if (error)
			dma_fence_set_error(&dependency->base, error);
		dma_fence_signal_locked(&dependency->base);
	}
	spin_unlock_irqrestore(&dependency->lock, flags);
}

static void npu_v01_dependency_done(struct dma_fence *fence,
				    struct dma_fence_cb *cb)
{
	struct npu_v01_dependency_fence *dependency =
		container_of(cb, struct npu_v01_dependency_fence, cb);
	int status = dma_fence_get_status_locked(fence);

	npu_v01_dependency_signal(dependency, status < 0 ? status : 0);
	dma_fence_put(&dependency->base);
}

static struct dma_fence *
npu_v01_dependency_create(struct npu_v01_device *npu,
			  struct dma_fence *source)
{
	struct npu_v01_dependency_fence *dependency;
	int ret;

	dependency = kzalloc_obj(*dependency);
	if (!dependency) {
		dma_fence_put(source);
		return ERR_PTR(-ENOMEM);
	}

	spin_lock_init(&dependency->lock);
	dependency->source = source;
	dma_fence_init64(&dependency->base, &npu_v01_dependency_ops,
			 &dependency->lock, npu->dependency_context,
			 atomic64_inc_return(&npu->dependency_seqno));
	dma_fence_get(&dependency->base);
	ret = dma_fence_add_callback(source, &dependency->cb,
				     npu_v01_dependency_done);
	if (ret) {
		int status = dma_fence_get_status(source);

		dma_fence_put(&dependency->base);
		npu_v01_dependency_signal(dependency, status < 0 ? status : 0);
	}

	return &dependency->base;
}

static void npu_v01_dependency_cancel(struct dma_fence *fence)
{
	struct npu_v01_dependency_fence *dependency;
	bool removed;

	if (!fence)
		return;
	dependency = container_of(fence, struct npu_v01_dependency_fence, base);
	removed = dma_fence_remove_callback(dependency->source, &dependency->cb);
	npu_v01_dependency_signal(dependency, -ENODEV);
	if (removed)
		dma_fence_put(&dependency->base);
}

static struct dma_buf *npu_v01_gem_export(struct drm_gem_object *obj, int flags)
{
	if (!dev_is_dma_coherent(obj->dev->dev))
		return ERR_PTR(-EOPNOTSUPP);
	return drm_gem_prime_export(obj, flags);
}

static struct drm_gem_object *
npu_v01_gem_import(struct drm_device *drm, struct dma_buf *dma_buf)
{
	if (!dev_is_dma_coherent(drm->dev))
		return ERR_PTR(-EOPNOTSUPP);
	return drm_gem_prime_import(drm, dma_buf);
}

static const struct drm_gem_object_funcs npu_v01_gem_funcs = {
	.free = npu_v01_gem_free,
	.export = npu_v01_gem_export,
	.print_info = drm_gem_shmem_object_print_info,
	.pin = drm_gem_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = drm_gem_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = drm_gem_shmem_object_mmap,
	.vm_ops = &drm_gem_shmem_vm_ops,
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

static struct drm_gem_object *
npu_v01_gem_prime_import_sg_table(struct drm_device *drm,
				  struct dma_buf_attachment *attach,
				  struct sg_table *sgt)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct drm_gem_object *obj;
	s64 total;

	obj = drm_gem_shmem_prime_import_sg_table(drm, attach, sgt);
	if (IS_ERR(obj))
		return obj;
	total = atomic64_add_return(obj->size, &npu->imported_bytes);
	if (total > NPU_V01_MAX_IMPORTED_BYTES) {
		atomic64_sub(obj->size, &npu->imported_bytes);
		drm_gem_object_put(obj);
		return ERR_PTR(-ENOSPC);
	}
	to_npu_v01_gem_object(obj)->import_accounted = true;
	return obj;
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

static void npu_v01_job_free(struct npu_v01_job *job)
{
	struct npu_v01_device *npu;
	u32 i;

	if (!job)
		return;
	npu = job->npu;
	if (job->metadata)
		dma_free_coherent(npu->drm.dev, job->metadata_bytes,
				  job->metadata, job->metadata_dma);
	if (job->package_snapshot)
		dma_free_coherent(npu->drm.dev, job->package_bytes,
				  job->package_snapshot, job->package_dma);
	for (i = 0; i < job->binding_count; i++)
		if (job->bindings[i].obj)
			drm_gem_object_put(job->bindings[i].obj);
	if (job->package)
		drm_gem_object_put(job->package);
	if (job->job_accounted) {
		atomic_dec(&npu->pending_jobs);
		wake_up_all(&npu->job_wait);
	}
	npu_v01_result_put(job->result);
	dma_fence_put(job->hw_fence);
	kfree(job->bindings);
	kfree(job);
}

static void npu_v01_reset(struct npu_v01_device *npu)
{
	u32 status;

	writel(0, npu->regs + NPU_V01_REG_IRQ_MASK);
	writel(NPU_V01_CONTROL_RESET, npu->regs + NPU_V01_REG_CONTROL);
	/* Never release DMA mappings while a reset is still draining requests. */
	while (readl_poll_timeout(npu->regs + NPU_V01_REG_STATUS, status,
				 !(status & NPU_V01_STATUS_BUSY), 10,
				 NPU_V01_JOB_TIMEOUT_MS * 1000))
		dev_err_ratelimited(npu->drm.dev,
			"reset drain stalled; retaining DMA resources\n");
	writel(NPU_V01_IRQ_ALL, npu->regs + NPU_V01_REG_IRQ_STATUS);
}

static void npu_v01_job_sync_cpu(struct npu_v01_job *job)
{
	u32 i, j;

	if (!job->device_owned)
		return;
	for (i = 0; i < job->binding_count; i++) {
		if (!job->bindings[i].sgt)
			continue;
		for (j = 0; j < i; j++)
			if (job->bindings[j].obj == job->bindings[i].obj)
				break;
		if (j == i)
			dma_sync_sgtable_for_cpu(job->npu->drm.dev,
						job->bindings[i].sgt,
						DMA_BIDIRECTIONAL);
	}
}

static void npu_v01_job_sync_device(struct npu_v01_job *job)
{
	u32 i, j;

	for (i = 0; i < job->binding_count; i++) {
		for (j = 0; j < i; j++)
			if (job->bindings[j].obj == job->bindings[i].obj)
				break;
		if (j == i)
			dma_sync_sgtable_for_device(job->npu->drm.dev,
						   job->bindings[i].sgt,
						   DMA_BIDIRECTIONAL);
	}
}

static void npu_v01_complete(struct npu_v01_job *job,
				    int result_error, int fence_error)
{
	if (job->result->complete)
		return;
	npu_v01_job_sync_cpu(job);
	job->device_owned = false;
	job->result->error = result_error;
	WRITE_ONCE(job->result->complete, true);
	if (fence_error)
		dma_fence_set_error(job->hw_fence, fence_error);
	dma_fence_signal(job->hw_fence);
}

static irqreturn_t npu_v01_irq(int irq, void *data)
{
	struct npu_v01_device *npu = data;
	struct npu_v01_job *job;
	struct npu_v01_result *result = NULL;
	u32 pending, status;
	bool fence_cookie;

	mutex_lock(&npu->job_lock);
	pending = readl(npu->regs + NPU_V01_REG_IRQ_STATUS) & NPU_V01_IRQ_ALL;
	if (!pending) {
		mutex_unlock(&npu->job_lock);
		return IRQ_NONE;
	}

	writel(pending, npu->regs + NPU_V01_REG_IRQ_STATUS);
	status = readl(npu->regs + NPU_V01_REG_STATUS);

	fence_cookie = dma_fence_begin_signalling();
	job = npu->current_job;
	if (job && !(status & NPU_V01_STATUS_BUSY) &&
	    (status & (NPU_V01_STATUS_DONE | NPU_V01_STATUS_FAULT))) {
		result = npu_v01_result_get(job->result);
		result->status = status;
		result->fault_code = readl(npu->regs + NPU_V01_REG_FAULT_CODE);
		result->fault_iova = npu_v01_readq(npu, NPU_V01_REG_FAULT_IOVA_LO);
		result->perf_cycles = npu_v01_readq(npu, NPU_V01_REG_PERF_CYCLES_LO);
		result->perf_dma_bytes = npu_v01_readq(npu, NPU_V01_REG_PERF_DMA_BYTES_LO);
		result->perf_ime_ops = npu_v01_readq(npu, NPU_V01_REG_PERF_IME_OPS_LO);
		result->perf_stalls = npu_v01_readq(npu, NPU_V01_REG_PERF_STALLS_LO);
		dma_rmb();
		npu->current_job = NULL;
		npu_v01_complete(job, 0,
				 status & NPU_V01_STATUS_FAULT ? -EIO : 0);
	}
	mutex_unlock(&npu->job_lock);
	dma_fence_end_signalling(fence_cookie);
	if (result) {
		wake_up_all(&result->wait);
		npu_v01_result_put(result);
	}

	return IRQ_HANDLED;
}

static struct dma_fence *npu_v01_sched_run_job(struct drm_sched_job *sched_job)
{
	struct npu_v01_job *job = to_npu_v01_job(sched_job);
	struct npu_v01_device *npu = job->npu;
	struct npu_v01_result *result = NULL;
	int ret;

	mutex_lock(&npu->job_lock);
	if (READ_ONCE(npu->removing)) {
		ret = -ENODEV;
		goto fail;
	}
	npu_v01_reset(npu);
	/* The scheduler has resolved all explicit and implicit dependencies. */
	npu_v01_job_sync_device(job);
	job->device_owned = true;
	npu->current_job = job;
	writel(NPU_V01_CONTROL_ENABLE, npu->regs + NPU_V01_REG_CONTROL);
	npu_v01_writeq(npu, NPU_V01_REG_KERNEL_IOVA_LO, job->package_dma);
	writel(job->package_bytes, npu->regs + NPU_V01_REG_KERNEL_BYTES);
	npu_v01_writeq(npu, NPU_V01_REG_CONTEXT_IOVA_LO, job->metadata_dma);
	writel(job->hart_mask, npu->regs + NPU_V01_REG_HART_MASK);
	dma_wmb();
	writel(NPU_V01_IRQ_ALL, npu->regs + NPU_V01_REG_IRQ_MASK);
	writel(1, npu->regs + NPU_V01_REG_DOORBELL);
	goto out;
fail:
	result = npu_v01_result_get(job->result);
	npu_v01_complete(job, ret, ret);
out:
	mutex_unlock(&npu->job_lock);
	if (result) {
		wake_up_all(&result->wait);
		npu_v01_result_put(result);
	}
	return dma_fence_get(job->hw_fence);
}

static enum drm_gpu_sched_stat
npu_v01_sched_timedout_job(struct drm_sched_job *sched_job)
{
	struct npu_v01_job *job = to_npu_v01_job(sched_job);
	struct npu_v01_device *npu = job->npu;
	struct npu_v01_result *result = NULL;
	bool fence_cookie;

	drm_sched_stop(&npu->scheduler, sched_job);
	fence_cookie = dma_fence_begin_signalling();
	mutex_lock(&npu->job_lock);
	if (npu->current_job == job) {
		npu->current_job = NULL;
		result = npu_v01_result_get(job->result);
	}
	if (result) {
		npu_v01_reset(npu);
		npu_v01_complete(job, -ETIMEDOUT, -ETIMEDOUT);
	}
	mutex_unlock(&npu->job_lock);
	dma_fence_end_signalling(fence_cookie);
	drm_sched_start(&npu->scheduler, -ETIMEDOUT);
	if (result) {
		wake_up_all(&result->wait);
		npu_v01_result_put(result);
	}
	return DRM_GPU_SCHED_STAT_RESET;
}

static void npu_v01_sched_free_job(struct drm_sched_job *sched_job)
{
	struct npu_v01_job *job = to_npu_v01_job(sched_job);

	drm_sched_job_cleanup(sched_job);
	job->sched_initialized = false;
	npu_v01_job_free(job);
}

static void npu_v01_sched_cancel_job(struct drm_sched_job *sched_job)
{
	struct npu_v01_job *job = to_npu_v01_job(sched_job);
	struct npu_v01_device *npu = job->npu;
	struct npu_v01_result *result = npu_v01_result_get(job->result);
	bool fence_cookie;

	fence_cookie = dma_fence_begin_signalling();
	mutex_lock(&npu->job_lock);
	if (npu->current_job == job) {
		npu_v01_reset(npu);
		npu->current_job = NULL;
	}
	npu_v01_complete(job, -ENODEV, -ENODEV);
	mutex_unlock(&npu->job_lock);
	dma_fence_end_signalling(fence_cookie);
	wake_up_all(&result->wait);
	npu_v01_result_put(result);
}

static const struct drm_sched_backend_ops npu_v01_sched_ops = {
	.run_job = npu_v01_sched_run_job,
	.timedout_job = npu_v01_sched_timedout_job,
	.free_job = npu_v01_sched_free_job,
	.cancel_job = npu_v01_sched_cancel_job,
};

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
	struct drm_gem_shmem_object *shmem;
	struct drm_gem_object *obj;
	struct sg_table *sgt;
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

	shmem = drm_gem_shmem_create(drm, args->size);
	if (IS_ERR(shmem)) {
		ret = PTR_ERR(shmem);
		goto out_dev_exit;
	}
	obj = &shmem->base;
	total = atomic64_add_return(obj->size, &npu->bo_bytes);
	if (total > NPU_V01_MAX_TOTAL_BO_BYTES) {
		atomic64_sub(obj->size, &npu->bo_bytes);
		ret = -ENOSPC;
		goto out_put_object;
	}
	npu_obj = to_npu_v01_gem_object(obj);
	npu_obj->local_accounted = true;

	/* Establish the persistent mapping before userspace can dirty these pages. */
	if (!dev_is_dma_coherent(drm->dev)) {
		sgt = drm_gem_shmem_get_pages_sgt(shmem);
		if (IS_ERR(sgt)) {
			ret = PTR_ERR(sgt);
			goto out_put_object;
		}
		dma_sync_sgtable_for_cpu(drm->dev, sgt, DMA_BIDIRECTIONAL);
	}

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

static int npu_v01_job_map_binding(struct npu_v01_job_binding *binding)
{
	struct sg_table *sgt;

	sgt = drm_gem_shmem_get_pages_sgt(to_drm_gem_shmem_obj(binding->obj));
	if (IS_ERR(sgt))
		return PTR_ERR(sgt);
	if (sgt->nents != 1 || sg_dma_len(sgt->sgl) < binding->obj->size)
		return -ERANGE;
	binding->sgt = sgt;
	binding->iova = sg_dma_address(sgt->sgl) + binding->offset;
	return 0;
}

static int npu_v01_ioctl_submit(struct drm_device *drm, void *data,
				struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct npu_v01_file *npu_file = file->driver_priv;
	struct drm_npu_v01_submit *args = data;
	struct drm_npu_v01_binding *bindings = NULL;
	struct npu_v01_binding_desc *descs;
	struct npu_v01_launch_context *context;
	struct npu_v01_result *result = NULL;
	struct npu_v01_job *job = NULL;
	struct drm_gem_object *package_put = NULL;
	struct drm_syncobj *out_syncobj = NULL;
	struct dma_fence_chain *out_chain = NULL;
	struct dma_fence *in_fence;
	struct iosys_map package_map;
	struct drm_exec exec;
	long wait_ret;
	bool quota_charged = false;
	u32 i;
	int cookie, ret = 0;

	if (!args->binding_count ||
	    args->binding_count > DRM_NPU_V01_MAX_BINDINGS ||
	    args->package_bytes < DRM_NPU_V01_PACKAGE_HEADER_BYTES ||
	    args->package_bytes > DRM_NPU_V01_MAX_PACKAGE_BYTES ||
	    !args->hart_mask || (args->hart_mask & ~NPU_V01_HART_MASK) ||
	    args->flags || args->pad || !args->out_syncobj || !args->out_point ||
	    (!args->in_syncobj && args->in_point))
		return -EINVAL;
	if (!drm_dev_enter(drm, &cookie))
		return -ENODEV;

	mutex_lock(&npu_file->lock);
	if (READ_ONCE(npu->removing) || drm_dev_is_unplugged(drm)) {
		ret = -ENODEV;
		goto out_unlock;
	}
	if (npu_file->result) {
		ret = -EBUSY;
		goto out_unlock;
	}
	if (atomic_inc_return(&npu->pending_jobs) > NPU_V01_MAX_PENDING_JOBS) {
		atomic_dec(&npu->pending_jobs);
		ret = -ENOSPC;
		goto out_unlock;
	}
	quota_charged = true;

	result = kzalloc_obj(*result);
	if (!result) {
		ret = -ENOMEM;
		goto out_free;
	}
	refcount_set(&result->refcount, 1);
	init_waitqueue_head(&result->wait);
	job = kzalloc_obj(*job);
	if (!job) {
		ret = -ENOMEM;
		goto out_free;
	}
	job->npu = npu;
	job->result = npu_v01_result_get(result);
	job->job_accounted = true;
	quota_charged = false;
	job->package_bytes = args->package_bytes;
	job->hart_mask = args->hart_mask;
	job->hw_fence = kzalloc_obj(*job->hw_fence);
	if (!job->hw_fence) {
		ret = -ENOMEM;
		goto out_free;
	}
	dma_fence_init64(job->hw_fence, &npu_v01_fence_ops,
			 &npu->fence_lock, npu->fence_context,
			 atomic64_inc_return(&npu->fence_seqno));

	bindings = memdup_array_user(u64_to_user_ptr(args->bindings),
				     args->binding_count, sizeof(*bindings));
	if (IS_ERR(bindings)) {
		ret = PTR_ERR(bindings);
		bindings = NULL;
		goto out_free;
	}
	job->bindings = kcalloc(args->binding_count, sizeof(*job->bindings), GFP_KERNEL);
	if (!job->bindings) {
		ret = -ENOMEM;
		goto out_free;
	}
	job->binding_count = args->binding_count;
	job->package = drm_gem_object_lookup(file, args->package_handle);
	if (!job->package) {
		ret = -ENOENT;
		goto out_free;
	}
	if (job->package_bytes > job->package->size) {
		ret = -EINVAL;
		goto out_free;
	}
	for (i = 0; i < job->binding_count; i++) {
		if (!(bindings[i].flags & DRM_NPU_V01_BINDING_ACCESS_MASK) ||
		    bindings[i].flags & ~DRM_NPU_V01_BINDING_ACCESS_MASK ||
		    !bindings[i].size || bindings[i].size > U32_MAX ||
		    bindings[i].offset > U64_MAX - bindings[i].size) {
			ret = -EINVAL;
			goto out_free;
		}
		job->bindings[i].obj = drm_gem_object_lookup(file, bindings[i].handle);
		if (!job->bindings[i].obj) {
			ret = -ENOENT;
			goto out_free;
		}
		if (bindings[i].offset + bindings[i].size > job->bindings[i].obj->size) {
			ret = -EINVAL;
			goto out_free;
		}
		job->bindings[i].offset = bindings[i].offset;
		job->bindings[i].size = bindings[i].size;
		job->bindings[i].flags = bindings[i].flags;
		ret = npu_v01_job_map_binding(&job->bindings[i]);
		if (ret)
			goto out_free;
	}
	job->package_snapshot =
		dma_alloc_coherent(drm->dev, job->package_bytes,
				   &job->package_dma, GFP_KERNEL);
	job->metadata_bytes = PAGE_ALIGN(sizeof(*context) +
					 job->binding_count * sizeof(*descs));
	job->metadata = dma_alloc_coherent(drm->dev, job->metadata_bytes,
					   &job->metadata_dma, GFP_KERNEL);
	if (!job->package_snapshot || !job->metadata) {
		ret = -ENOMEM;
		goto out_free;
	}
	memset(job->metadata, 0, job->metadata_bytes);
	context = job->metadata;
	descs = job->metadata + sizeof(*context);
	for (i = 0; i < job->binding_count; i++) {
		descs[i].iova = cpu_to_le64(job->bindings[i].iova);
		descs[i].bytes = cpu_to_le32(job->bindings[i].size);
		descs[i].flags = cpu_to_le32(job->bindings[i].flags);
	}
	context->abi_major = cpu_to_le16(NPU_V01_CONTEXT_ABI_MAJOR);
	context->abi_minor = cpu_to_le16(NPU_V01_CONTEXT_ABI_MINOR);
	context->binding_count = cpu_to_le16(job->binding_count);
	context->bindings_iova = cpu_to_le64(job->metadata_dma + sizeof(*context));
	context->workgroup_x = cpu_to_le32(1);
	context->workgroup_y = cpu_to_le32(1);
	context->workgroup_z = cpu_to_le32(1);

	ret = drm_sched_job_init(&job->sched_job, &npu_file->sched_entity,
				 1, NULL, file->client_id);
	if (ret)
		goto out_free;
	job->sched_initialized = true;
	if (args->in_syncobj) {
		ret = drm_syncobj_find_fence(file, args->in_syncobj,
					     args->in_point, 0, &in_fence);
		if (ret)
			goto out_free;
		in_fence = npu_v01_dependency_create(npu, in_fence);
		if (IS_ERR(in_fence)) {
			ret = PTR_ERR(in_fence);
			goto out_free;
		}
		result->input_fence = dma_fence_get(in_fence);
		ret = drm_sched_job_add_dependency(&job->sched_job, in_fence);
		if (ret)
			goto out_free;
	}
	out_syncobj = drm_syncobj_find(file, args->out_syncobj);
	if (!out_syncobj) {
		ret = -ENOENT;
		goto out_free;
	}
	out_chain = dma_fence_chain_alloc();
	if (!out_chain) {
		ret = -ENOMEM;
		goto out_free;
	}

	drm_exec_init(&exec, DRM_EXEC_INTERRUPTIBLE_WAIT | DRM_EXEC_IGNORE_DUPLICATES,
		      job->binding_count + 1);
	drm_exec_until_all_locked(&exec) {
		ret = drm_exec_lock_obj(&exec, job->package);
		drm_exec_retry_on_contention(&exec);
		if (ret)
			goto out_exec;
		for (i = 0; i < job->binding_count; i++) {
			ret = drm_exec_lock_obj(&exec, job->bindings[i].obj);
			drm_exec_retry_on_contention(&exec);
			if (ret)
				goto out_exec;
		}
	}
	do {
		if (READ_ONCE(npu->removing)) {
			ret = -ENODEV;
			goto out_exec;
		}
		wait_ret = dma_resv_wait_timeout(job->package->resv,
						DMA_RESV_USAGE_WRITE, true,
						msecs_to_jiffies(100));
	} while (!wait_ret);
	if (wait_ret <= 0) {
		ret = wait_ret ? wait_ret : -ETIME;
		goto out_exec;
	}
	ret = drm_gem_shmem_vmap_locked(to_drm_gem_shmem_obj(job->package), &package_map);
	if (ret)
		goto out_exec;
	iosys_map_memcpy_from(job->package_snapshot, &package_map, 0,
			      job->package_bytes);
	drm_gem_shmem_vunmap_locked(to_drm_gem_shmem_obj(job->package), &package_map);

	for (i = 0; i < job->binding_count; i++) {
		struct drm_sched_job *sched_job = &job->sched_job;
		struct drm_gem_object *obj = job->bindings[i].obj;
		bool write = job->bindings[i].flags & DRM_NPU_V01_BINDING_WRITE;

		ret = dma_resv_reserve_fences(obj->resv, 1);
		if (ret)
			goto out_exec;
		ret = drm_sched_job_add_implicit_dependencies(sched_job, obj, write);
		if (ret)
			goto out_exec;
	}
	drm_sched_job_arm(&job->sched_job);
	for (i = 0; i < job->binding_count; i++) {
		enum dma_resv_usage usage =
			job->bindings[i].flags & DRM_NPU_V01_BINDING_WRITE ?
			DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ;

		dma_resv_add_fence(job->bindings[i].obj->resv,
				   &job->sched_job.s_fence->finished, usage);
	}
	package_put = job->package;
	job->package = NULL;
	drm_syncobj_add_point(out_syncobj, out_chain,
			      &job->sched_job.s_fence->finished, args->out_point);
	out_chain = NULL;
	npu_file->result = result;
	result = NULL;
	drm_sched_entity_push_job(&job->sched_job);
	job = NULL;

out_exec:
	drm_exec_fini(&exec);
out_free:
	if (result)
		npu_v01_dependency_cancel(result->input_fence);
	if (job && job->sched_initialized) {
		drm_sched_job_cleanup(&job->sched_job);
		job->sched_initialized = false;
	}
	npu_v01_job_free(job);
	if (quota_charged)
		atomic_dec(&npu->pending_jobs);
	drm_gem_object_put(package_put);
	npu_v01_result_put(result);
	dma_fence_chain_free(out_chain);
	if (out_syncobj)
		drm_syncobj_put(out_syncobj);
	kfree(bindings);
out_unlock:
	mutex_unlock(&npu_file->lock);
	drm_dev_exit(cookie);
	return ret;
}

static int npu_v01_ioctl_wait(struct drm_device *drm, void *data,
			      struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct npu_v01_file *npu_file = file->driver_priv;
	struct drm_npu_v01_wait *args = data;
	struct npu_v01_result *result;
	signed long timeout, wait_ret;
	int cookie, ret = 0;

	if (args->timeout_ns < -1 || args->flags || args->pad)
		return -EINVAL;
	if (!drm_dev_enter(drm, &cookie))
		return -ENODEV;

	mutex_lock(&npu_file->lock);
	result = npu_file->result;
	if (!result) {
		ret = -EINVAL;
		mutex_unlock(&npu_file->lock);
		goto out_dev_exit;
	}
	npu_v01_result_get(result);
	mutex_unlock(&npu_file->lock);

	if (!READ_ONCE(result->complete)) {
		if (args->timeout_ns == -1) {
			ret = wait_event_interruptible(result->wait,
						       READ_ONCE(result->complete) ||
						       READ_ONCE(npu->removing));
		} else {
			timeout = drm_timeout_abs_to_jiffies(args->timeout_ns);
			wait_ret = wait_event_interruptible_timeout(result->wait,
								    READ_ONCE(result->complete) ||
								    READ_ONCE(npu->removing),
								    timeout);
			if (wait_ret < 0)
				ret = wait_ret;
			else if (!wait_ret)
				ret = -ETIME;
		}
		if (ret)
			goto out_put_result;
	}

	mutex_lock(&npu_file->lock);
	if (npu_file->result != result) {
		ret = -EINVAL;
		goto out_unlock_file;
	}
	mutex_lock(&npu->job_lock);
	if (READ_ONCE(npu->removing))
		ret = -ENODEV;
	else
		ret = result->error;
	if (!ret && READ_ONCE(result->complete)) {
		args->status = result->status;
		args->fault_code = result->fault_code;
		args->fault_iova = result->fault_iova;
		args->perf_cycles = result->perf_cycles;
		args->perf_dma_bytes = result->perf_dma_bytes;
		args->perf_ime_ops = result->perf_ime_ops;
		args->perf_stalls = result->perf_stalls;
	}
	mutex_unlock(&npu->job_lock);

	if (ret == -ENODEV)
		goto out_unlock_file;
	npu_file->result = NULL;
	npu_v01_result_put(result);

out_unlock_file:
	mutex_unlock(&npu_file->lock);
out_put_result:
	npu_v01_result_put(result);
out_dev_exit:
	drm_dev_exit(cookie);
	return ret;
}

static void npu_v01_file_entity_fini(struct npu_v01_file *npu_file)
{
	npu_v01_dependency_cancel(npu_file->result ?
				  npu_file->result->input_fence : NULL);
	if (!npu_file->entity_initialized)
		return;

	drm_sched_entity_kill(&npu_file->sched_entity);
	drm_sched_entity_fini(&npu_file->sched_entity);
	npu_file->entity_initialized = false;
}

static int npu_v01_open(struct drm_device *drm, struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct drm_gpu_scheduler *sched = &npu->scheduler;
	struct npu_v01_file *npu_file;
	int ret;

	npu_file = kzalloc_obj(*npu_file);
	if (!npu_file)
		return -ENOMEM;

	mutex_init(&npu_file->lock);
	INIT_LIST_HEAD(&npu_file->node);
	ret = drm_sched_entity_init(&npu_file->sched_entity,
				    DRM_SCHED_PRIORITY_NORMAL, &sched, 1, NULL);
	if (ret) {
		mutex_destroy(&npu_file->lock);
		kfree(npu_file);
		return ret;
	}
	npu_file->entity_initialized = true;
	mutex_lock(&npu->files_lock);
	if (READ_ONCE(npu->removing)) {
		mutex_unlock(&npu->files_lock);
		npu_v01_file_entity_fini(npu_file);
		mutex_destroy(&npu_file->lock);
		kfree(npu_file);
		return -ENODEV;
	}
	list_add_tail(&npu_file->node, &npu->files);
	mutex_unlock(&npu->files_lock);
	file->driver_priv = npu_file;
	return 0;
}

static void npu_v01_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct npu_v01_device *npu = to_npu_v01(drm);
	struct npu_v01_file *npu_file = file->driver_priv;

	mutex_lock(&npu->files_lock);
	mutex_lock(&npu_file->lock);
	if (!list_empty(&npu_file->node))
		list_del_init(&npu_file->node);
	npu_v01_file_entity_fini(npu_file);
	mutex_unlock(&npu_file->lock);
	mutex_unlock(&npu->files_lock);
	npu_v01_result_put(npu_file->result);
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
	.driver_features = DRIVER_COMPUTE_ACCEL | DRIVER_GEM |
			   DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
	.open = npu_v01_open,
	.postclose = npu_v01_postclose,
	.gem_create_object = npu_v01_gem_create_object,
	.gem_prime_import_sg_table = npu_v01_gem_prime_import_sg_table,
	.gem_prime_import = npu_v01_gem_import,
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
	struct drm_sched_init_args sched_args = {
		.ops = &npu_v01_sched_ops,
		.num_rqs = DRM_SCHED_PRIORITY_COUNT,
		.credit_limit = 1,
		.timeout = msecs_to_jiffies(NPU_V01_JOB_TIMEOUT_MS),
		.name = "npu-v01",
		.dev = &pdev->dev,
	};
	struct iommu_domain *domain;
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
	dma_set_max_seg_size(&pdev->dev, UINT_MAX);
	domain = iommu_get_domain_for_dev(&pdev->dev);
	if (!domain || !iommu_is_dma_domain(domain))
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "DMA IOMMU domain is required\n");

	npu->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(npu->regs))
		return PTR_ERR(npu->regs);

	mutex_init(&npu->job_lock);
	spin_lock_init(&npu->fence_lock);
	mutex_init(&npu->files_lock);
	INIT_LIST_HEAD(&npu->files);
	atomic64_set(&npu->bo_bytes, 0);
	atomic64_set(&npu->imported_bytes, 0);
	atomic_set(&npu->pending_jobs, 0);
	init_waitqueue_head(&npu->job_wait);
	npu->fence_context = dma_fence_context_alloc(1);
	npu->dependency_context = dma_fence_context_alloc(1);
	atomic64_set(&npu->fence_seqno, 0);
	atomic64_set(&npu->dependency_seqno, 0);
	platform_set_drvdata(pdev, npu);

	irq = platform_get_irq_byname(pdev, "completion");
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(&pdev->dev, irq, NULL, npu_v01_irq,
					IRQF_ONESHOT,
			       "npu-v01-completion", npu);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to request completion IRQ\n");

	irq = platform_get_irq_byname(pdev, "fault");
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(&pdev->dev, irq, NULL, npu_v01_irq,
					IRQF_ONESHOT,
			       "npu-v01-fault", npu);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to request fault IRQ\n");

	if (readl(npu->regs + NPU_V01_REG_DEVICE_ID) != NPU_V01_DEVICE_ID)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "unexpected device ID\n");

	ret = drm_sched_init(&npu->scheduler, &sched_args);
	if (ret)
		return ret;
	npu_v01_reset(npu);
	ret = drm_dev_register(&npu->drm, 0);
	if (ret) {
		drm_sched_fini(&npu->scheduler);
		return ret;
	}

	dev_info(&pdev->dev, "registered DRM accelerator\n");
	return 0;
}

static void npu_v01_remove(struct platform_device *pdev)
{
	struct npu_v01_device *npu = platform_get_drvdata(pdev);
	struct npu_v01_file *npu_file;
	struct npu_v01_job *job;
	struct npu_v01_result *result = NULL;
	bool fence_cookie;

	/* Serialize the removal transition against run_job() and its MMIO. */
	mutex_lock(&npu->job_lock);
	WRITE_ONCE(npu->removing, true);
	mutex_unlock(&npu->job_lock);

	mutex_lock(&npu->files_lock);
	list_for_each_entry(npu_file, &npu->files, node) {
		mutex_lock(&npu_file->lock);
		if (npu_file->result)
			wake_up_all(&npu_file->result->wait);
		mutex_unlock(&npu_file->lock);
	}
	mutex_unlock(&npu->files_lock);
	drm_dev_unplug(&npu->drm);

	mutex_lock(&npu->files_lock);
	list_for_each_entry(npu_file, &npu->files, node) {
		mutex_lock(&npu_file->lock);
		npu_v01_file_entity_fini(npu_file);
		mutex_unlock(&npu_file->lock);
	}
	mutex_unlock(&npu->files_lock);

	fence_cookie = dma_fence_begin_signalling();
	mutex_lock(&npu->job_lock);
	job = npu->current_job;
	npu->current_job = NULL;
	if (job)
		result = npu_v01_result_get(job->result);
	npu_v01_reset(npu);

	if (job)
		npu_v01_complete(job, -ENODEV, -ENODEV);
	mutex_unlock(&npu->job_lock);

	dma_fence_end_signalling(fence_cookie);
	if (result) {
		wake_up_all(&result->wait);
		npu_v01_result_put(result);
	}
	drm_sched_fini(&npu->scheduler);
	wait_event(npu->job_wait, !atomic_read(&npu->pending_jobs));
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
