// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <kunit/visibility.h>
#include <linux/irq.h>
#include <linux/irq_sim.h>
#include <linux/irqdomain.h>
#include <linux/list.h>
#include <linux/vmalloc.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_kunit_helpers.h>

#include "tests/panthor_kunit_helpers.h"

#include "panthor_device.h"
#include "panthor_gem.h"
#include "panthor_gpu_metrics.h"
#include "panthor_mmu.h"
#include "panthor_regs.h"
#include "panthor_props.h"

#define PANTHOR_REG_SIZE_MAX 0x480000

struct panthor_kunit_gpu_write_callback {
	struct list_head node;
	u32 reg_start;
	u32 reg_end;
	void (*on_write)(struct kunit *test, u32 reg, u32 val);
};

struct panthor_kunit_helper_data {
	struct panthor_device *ptdev;
	u8 *reg_buf;
	struct list_head callback_list;
	struct list_head irq_list;
};

struct panthor_mock_irq_data {
	struct irq_domain *sim_domain;
	int nr_irqs;
};

struct dev_irq {
	struct list_head node;
	int irq_id;
	struct panthor_irq_config irq_config;
};

void panthor_kunit_helper_on_write(struct panthor_device *ptdev, u32 reg, u32 val)
{
	struct kunit *test = ptdev->test;
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	struct panthor_kunit_gpu_write_callback *cb;

	list_for_each_entry(cb, &data->callback_list, node) {
		if (reg >= cb->reg_start && reg < cb->reg_end)
			cb->on_write(test, reg, val);
	}
}

static void panthor_kunit_helper_remove_gpu_write_all_handlers(void *userdata)
{
	struct kunit *test = userdata;
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	struct panthor_kunit_gpu_write_callback *cb, *tmp;

	list_for_each_entry_safe(cb, tmp, &data->callback_list, node) {
		list_del(&cb->node);
		kunit_kfree(test, cb);
	}
}

void panthor_kunit_helper_remove_gpu_write_handler(struct kunit *test, u32 reg)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	struct panthor_kunit_gpu_write_callback *cb, *tmp;

	list_for_each_entry_safe(cb, tmp, &data->callback_list, node) {
		if (cb->reg_start == reg) {
			list_del(&cb->node);
			kunit_kfree(test, cb);
			return;
		}
	}
}

void panthor_kunit_helper_set_gpu_write_handler(
	struct kunit *test,
	u32 reg_start, u32 reg_end,
	void (*on_write)(struct kunit *test, u32 reg, u32 val))
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	struct panthor_kunit_gpu_write_callback *cb;

	cb = kunit_kzalloc(test, sizeof(*cb), GFP_KERNEL);
	INIT_LIST_HEAD(&cb->node);
	cb->reg_start = reg_start;
	cb->reg_end = !reg_end ? reg_start + 4 : reg_end;
	cb->on_write = on_write;

	list_add_tail(&cb->node, &data->callback_list);

	kunit_add_action(test, panthor_kunit_helper_remove_gpu_write_all_handlers, test);
}

void panthor_kunit_helper_reg_reset(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data->reg_buf);

	memset(data->reg_buf, 0, PANTHOR_REG_SIZE_MAX);
}

u32 panthor_kunit_helper_reg_get(struct kunit *test, u32 reg)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	u32 *ptr;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data->reg_buf);

	ptr = (u32 *)(data->reg_buf + reg);

	KUNIT_ASSERT_LE(test, reg + sizeof(u32), PANTHOR_REG_SIZE_MAX);

	return *ptr;
}

void panthor_kunit_helper_reg_set(struct kunit *test, u32 reg, u32 val)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	u32 *ptr;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data->reg_buf);

	ptr = (u32 *)(data->reg_buf + reg);

	KUNIT_ASSERT_LE(test, reg + sizeof(u32), PANTHOR_REG_SIZE_MAX);

	*ptr = val;
}

void panthor_kunit_helper_reg_set64(struct kunit *test, u32 reg, u64 val)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	u64 *ptr;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data->reg_buf);

	ptr = (u64 *)(data->reg_buf + reg);

	KUNIT_ASSERT_LE(test, reg + sizeof(u64), PANTHOR_REG_SIZE_MAX);

	*ptr = val;
}

void panthor_kunit_helper_gpu_id_set(struct kunit *test, u64 gpu_id)
{
	if (GPU_ARCH_MAJOR(lower_32_bits(gpu_id)) == GPU2_COMPAT)
		panthor_kunit_helper_reg_set64(test, GPU_ID, gpu_id);
	else
		panthor_kunit_helper_reg_set(test, GPU_ID, lower_32_bits(gpu_id));
}

void panthor_kunit_helper_window_status_open_set(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	u32 val;
	u32 *ptr = (u32 *)(data->reg_buf + WINDOW_STATUS);

	val = *ptr | WINDOW_STATUS_WINDOW_OPEN;
	panthor_kunit_helper_reg_set(test, WINDOW_STATUS, val);
}

struct panthor_device *panthor_kunit_helper_alloc_panthor_device(struct kunit *test,
								 struct device *dev)
{
	struct panthor_device *ptdev;
	struct drm_driver *driver;

	driver = panthor_mock_drv_alloc_driver(test, dev);

	ptdev = (struct panthor_device *)__drm_kunit_helper_alloc_drm_device_with_driver(
		test, dev, sizeof(*ptdev), offsetof(struct panthor_device, base), driver);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ptdev);

	ptdev->test = test;

	return ptdev;
}
EXPORT_SYMBOL_IF_KUNIT(panthor_kunit_helper_alloc_panthor_device);

struct panthor_device *panthor_kunit_helper_get_ptdev(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data->ptdev);
	return data->ptdev;
}

struct panthor_file *panthor_kunit_helper_alloc_pfile(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct drm_file *drm_file;
	struct file *file;
	int ret;

	file = mock_drm_getfile(ptdev->base.primary, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, file);

	drm_file = (struct drm_file *)file->private_data;

	ret = panthor_mock_drv_panthor_open(test, drm_file);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return drm_file->driver_priv;
}

int panthor_kunit_helper_create_vm_id(struct kunit *test, struct panthor_file *pfile)
{
	struct drm_panthor_vm_create args = { 0 };
	u8 va_bits = 0;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pfile->ptdev);

	if (!pfile->ptdev->props)
		panthor_mock_props_init(test);

	va_bits = pfile->ptdev->props->mmu_va_bits;

	args.user_va_range = (1ULL << va_bits) - ((1ULL << va_bits) >> 3);

	return panthor_vm_pool_create_vm(pfile, &args);
}

static void panthor_kunit_helper_free_regs(void *ctx)
{
	vfree(ctx);
}

int panthor_kunit_helper_panthor_device_test_init(struct kunit *test)
{
	struct panthor_kunit_helper_data *data;
	struct panthor_kunit_context *ctx;
	struct panthor_device *ptdev;
	struct device *dev;

	ctx = (typeof(ctx))test->priv;
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	data = kunit_kzalloc(test, sizeof(*data), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data);

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ptdev = panthor_kunit_helper_alloc_panthor_device(test, dev);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ptdev);
	init_rwsem(&ptdev->protm.sync_lock);
	init_rwsem(&ptdev->fw_trace.mask_lock);
	spin_lock_init(&ptdev->phys_mem_total_lock);
	ptdev->phys_mem_total = 0;

	data->reg_buf = vzalloc(PANTHOR_REG_SIZE_MAX);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, data->reg_buf);
	kunit_add_action(test, panthor_kunit_helper_free_regs, data->reg_buf);

	INIT_LIST_HEAD(&data->callback_list);
	INIT_LIST_HEAD(&data->irq_list);

	ptdev->iomem = (void *)data->reg_buf;

	ptdev->gpu_metrics = kunit_kzalloc(test, sizeof(*ptdev->gpu_metrics), GFP_KERNEL);

	data->ptdev = ptdev;
	ctx->helper = data;

#ifdef CONFIG_DEBUG_FS
	mutex_init(&ptdev->gems.lock);
	INIT_LIST_HEAD(&ptdev->gems.node);
#endif

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(panthor_kunit_helper_panthor_device_test_init);

static void panthor_kunit_helper_irq_term(void *userdata)
{
	struct kunit *test = userdata;
	struct panthor_kunit_context *ctx = test->priv;

	irq_domain_remove_sim(ctx->irq_data->sim_domain);
}

static struct irq_sim_ops irq_sim_ops = {
	.irq_sim_irq_released = NULL,
	.irq_sim_irq_requested = NULL,
};

int panthor_kunit_helper_irq_init(struct kunit *test, int nr_irqs)
{
	struct panthor_mock_irq_data *irq;
	struct panthor_kunit_context *ctx = test->priv;

	irq = kunit_kzalloc(test, sizeof(*irq), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, irq);

	irq->sim_domain = irq_domain_create_sim_full(NULL, nr_irqs, &irq_sim_ops, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(irq->sim_domain));

	ctx->irq_data = irq;

	kunit_add_action(test, panthor_kunit_helper_irq_term, test);

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(panthor_kunit_helper_irq_init);

static void panthor_kunit_helper_irq_release(void *userdata)
{
	struct dev_irq *dev_irq = userdata;

	free_irq(dev_irq->irq_id, dev_irq);
	irq_dispose_mapping(dev_irq->irq_id);
}

static irqreturn_t wrapper_irq_handler(int irq, void *dev_id)
{
	struct dev_irq *dev_irq = dev_id;

	return dev_irq->irq_config.handler(irq, dev_irq->irq_config.userdata);
}

static struct dev_irq *get_irq_dev(struct kunit *test, int irq_id)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	struct dev_irq *dev_irq;

	list_for_each_entry(dev_irq, &data->irq_list, node) {
		if (irq_id != dev_irq->irq_id)
			continue;
		return dev_irq;
	}
	return NULL;
}

static void panthor_kunit_helper_irq_eval(struct kunit *test, struct dev_irq *dev_irq)
{
	struct panthor_irq_config *cfg;
	u32 rawstat;
	u32 mask;
	u32 status;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev_irq);
	cfg = &dev_irq->irq_config;
	rawstat = panthor_kunit_helper_reg_get(test, cfg->regs.rawstat);
	mask = panthor_kunit_helper_reg_get(test, cfg->regs.mask);
	status = rawstat & mask;
	panthor_kunit_helper_reg_set(test, cfg->regs.status, status);

	if (status)
		panthor_kunit_helper_irq_raise(test, dev_irq->irq_id);
}

void panthor_kunit_helper_irq_rawstat_set(struct kunit *test,
					int irq_id, u32 val, u32 mask)
{
	struct dev_irq *dev_irq = get_irq_dev(test, irq_id);
	struct panthor_irq_config *cfg;
	u32 rawstat;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev_irq);
	cfg = &dev_irq->irq_config;
	rawstat = panthor_kunit_helper_reg_get(test, cfg->regs.rawstat);
	/* update only the required bits */
	rawstat = (rawstat & ~mask) | (val & mask);

	panthor_kunit_helper_reg_set(test, cfg->regs.rawstat, rawstat);

	panthor_kunit_helper_irq_eval(test, dev_irq);
}

static void irq_mask_on_write(struct kunit *test, u32 reg, const u32 val)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	struct dev_irq *dev_irq;

	/* if we modify the rawstat register,
	 * we also need to change the status register and vice versa
	 */
	list_for_each_entry(dev_irq, &data->irq_list, node) {
		if (reg != dev_irq->irq_config.regs.mask)
			continue;

		panthor_kunit_helper_reg_set(test, dev_irq->irq_config.regs.mask, val);
		panthor_kunit_helper_irq_eval(test, dev_irq);
	}
}

static void irq_clr_on_write(struct kunit *test, u32 reg, const u32 val)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	struct dev_irq *dev_irq;

	/* on irq clear we need to clear irq status and rawstat */
	list_for_each_entry(dev_irq, &data->irq_list, node) {
		if (reg != dev_irq->irq_config.regs.clear)
			continue;
		panthor_kunit_helper_irq_rawstat_set(test, dev_irq->irq_id, 0, val);
	}
}

int panthor_kunit_helper_irq_request(struct kunit *test, test_irq_handler irq_handler,
					void *userdata)
{
	struct panthor_irq_config config = {
		.userdata = userdata,
		.handler = irq_handler,
	};

	return panthor_kunit_helper_irq_register_handler(test, &config);
}

int panthor_kunit_helper_irq_register_handler(struct kunit *test,
							struct panthor_irq_config *irq_config)
{
	struct panthor_kunit_context *ctx = test->priv;
	struct panthor_kunit_helper_data *data = ctx->helper;
	struct panthor_mock_irq_data *irq_data = ctx->irq_data;
	struct dev_irq *dev_irq = kunit_kzalloc(test, sizeof(*dev_irq), GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, irq_config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev_irq);

	INIT_LIST_HEAD(&dev_irq->node);
	dev_irq->irq_id = irq_create_mapping(irq_data->sim_domain, irq_data->nr_irqs++);
	dev_irq->irq_config = *irq_config;

	ret = request_irq(dev_irq->irq_id, wrapper_irq_handler, 0, "kunit-irq", dev_irq);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kunit_add_action(test, panthor_kunit_helper_irq_release, dev_irq);

	list_add_tail(&dev_irq->node, &data->irq_list);
	if (dev_irq->irq_config.regs.clear && dev_irq->irq_config.regs.status &&
		dev_irq->irq_config.regs.rawstat && dev_irq->irq_config.regs.mask) {
		/* register the IRQ CLEAR handler */
		panthor_kunit_helper_set_gpu_write_handler(test,
			dev_irq->irq_config.regs.clear, 0,
			irq_clr_on_write);
		/* register the IRQ MASK handler */
		panthor_kunit_helper_set_gpu_write_handler(test,
			dev_irq->irq_config.regs.mask, 0,
			irq_mask_on_write);
	}
	return dev_irq->irq_id;
}

int panthor_kunit_helper_irq_raise(struct kunit *test, int irq)
{
	return irq_set_irqchip_state(irq, IRQCHIP_STATE_PENDING, true);
}
EXPORT_SYMBOL_IF_KUNIT(panthor_kunit_helper_irq_raise);

void panthor_kunit_context_init(struct kunit *test)
{
	struct panthor_kunit_context *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx);

	test->priv = ctx;
}
