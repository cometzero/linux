/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

#ifndef __PANTHOR_KUNIT_H__
#define __PANTHOR_KUNIT_H__

#include <linux/irqreturn.h>
#include <linux/types.h>

#define SET_CONST(__type, __ptr, __val) (*(__type *)(__ptr) = (__val))
#define SET_CONST_U32(__ptr, __val) SET_CONST(u32, __ptr, __val)
#define SET_CONST_U64(__ptr, __val) SET_CONST(u64, __ptr, __val)

#define AM_GPU_ID 0x0f080003f0000000

struct device;
struct kunit;
struct drm_file;
struct panthor_device;
struct panthor_file;
struct panthor_fw_global_input_iface;
struct panthor_fw_global_output_iface;
struct panthor_group;
struct panthor_kunit_helper_data;
struct panthor_mock_sched_data;
struct panthor_mock_fw_am_data;
struct panthor_mock_fw_csf_data;
struct panthor_mock_irq_data;

typedef irqreturn_t (*test_irq_handler)(int irq, void *dev_id);

struct panthor_kunit_context {
	struct panthor_kunit_helper_data *helper;
	struct panthor_mock_fw_am_data *am_fw;
	struct panthor_mock_fw_csf_data *csf_fw;
	struct panthor_mock_sched_data *sched_data;
	void *test_ctx;
	struct panthor_mock_irq_data *irq_data;
	void *priv;
};

struct panthor_irq_config {
	struct {
		u32 rawstat;
		u32 clear;
		u32 mask;
		u32 status;
	} regs;
	test_irq_handler handler;
	void *userdata;
};

void panthor_mock_fw_modify_ack(
	struct kunit *test,
	void (*op)(struct panthor_fw_global_input_iface *input,
		   struct panthor_fw_global_output_iface *output));

#ifdef CONFIG_DRM_PANTHOR_FW_SCHED
int panthor_mock_fw_am_init(struct kunit *test, u32 max_csg, u32 max_cs_per_csg);
int panthor_mock_sched_am_init(struct kunit *test);
struct panthor_group *panthor_mock_sched_am_group_create(struct kunit *test,
							 struct panthor_file *pfile, int vm_id,
							 u32 queues_count);
#else
int panthor_mock_fw_csf_init(struct kunit *test, u32 max_csg, u32 max_cs_per_csg);
#endif

int panthor_mock_mmu_init(struct kunit *test);

int panthor_gpu_lost_mock_sched_init(struct kunit *test, u32 num_groups);

void set_suspend_info(struct panthor_mock_sched_data *ctx, u32 csg_id);

/**
 * panthor_mock_hw_bind_to_gpu_id - bind to a GPU's panthor_hw structure.
 * @test: A pointer to the 'struct kunit' test context for the current test.
 * @gpu_id: 64-bit or 32-bit GPU ID.
 *
 * This function parses @gpu_id and binds a matching 'struct panthor_hw' to
 * ptdev->hw. This allows KUnit tests to bind a particular architecture's HW
 * abstraction for testing. This is particularly useful for getting an
 * architecture's base address offsets.
 *
 * Additionally, given that ptdev->hw is globally accessible, the function
 * pointers in ptdev->hw->ops can be overridden by KUnit tests with stubs or
 * alternative routines.
 *
 * Return: 0 on success.
 */
int panthor_mock_hw_bind_to_gpu_id(struct kunit *test, u64 gpu_id);

/**
 * panthor_mock_hw_init - binds a dummy panthor_hw structure to panthor_device.
 * @test: A pointer to the 'struct kunit' test context for the current test.
 *
 * None of the fields in panthor_hw are set apart from the function pointers in
 * ptdev->hw->ops, which are made to always pass, to prevent null pointer
 * dereferences.
 *
 * Return: 0 on success.
 */
int panthor_mock_hw_init(struct kunit *test);

int panthor_mock_props_init(struct kunit *test);

int panthor_mock_device_init(struct kunit *test);

int panthor_mock_drv_panthor_open(struct kunit *test, struct drm_file *file);
struct drm_driver *panthor_mock_drv_alloc_driver(struct kunit *test, struct device *dev);
void panthor_mock_drv_drain_cleanup(void);

void panthor_kunit_context_init(struct kunit *test);

void panthor_kunit_helper_on_write(struct panthor_device *ptdev, u32 reg, u32 val);

void panthor_kunit_helper_reg_reset(struct kunit *test);
void panthor_kunit_helper_reg_set(struct kunit *test, u32 reg, u32 val);
void panthor_kunit_helper_reg_set64(struct kunit *test, u32 reg, u64 val);
u32 panthor_kunit_helper_reg_get(struct kunit *test, u32 reg);
void panthor_kunit_helper_gpu_id_set(struct kunit *test, u64 gpu_id);
void panthor_kunit_helper_window_status_open_set(struct kunit *test);

void panthor_kunit_helper_set_gpu_write_handler(
	struct kunit *test,
	u32 reg_start, u32 reg_end,
	void (*on_write)(struct kunit *test, u32 reg, u32 val));
void panthor_kunit_helper_remove_gpu_write_handler(struct kunit *test, u32 reg);

struct panthor_device *
panthor_kunit_helper_alloc_panthor_device(struct kunit *test,
					  struct device *dev);
struct panthor_device *panthor_kunit_helper_get_ptdev(struct kunit *test);

struct panthor_file *panthor_kunit_helper_alloc_pfile(struct kunit *test);

int panthor_kunit_helper_create_vm_id(struct kunit *test, struct panthor_file *pfile);

/**
 * panthor_kunit_helper_panthor_device_test_init - creates a panthor_device
 * @test: A pointer to the 'struct kunit' test context for the current test.
 *
 * This function provides barebones panthor_device structure with a mocked iomem
 * and is stored within @test. The pointer to this 'struct panthor_device' can
 * be obtained through panthor_kunit_helper_get_ptdev().
 *
 * Test writers are expected to call the respective
 * panthor_mock_<subsystem>_init() functions to initialize only the subsystem
 * required for testing.
 *
 * Register values can be modified using panthor_kunit_helper_reg_set[64]() and
 * are zero-allocated as part of this function.
 *
 * Return: 0 on success, negative error code otherwise.
 */
int panthor_kunit_helper_panthor_device_test_init(struct kunit *test);

int panthor_kunit_helper_irq_init(struct kunit *test, int nr_irqs);

int panthor_kunit_helper_irq_request(struct kunit *test, test_irq_handler irq_handler,
				     void *userdata);

int panthor_kunit_helper_irq_register_handler(struct kunit *test,
					struct panthor_irq_config *config);

int panthor_kunit_helper_irq_raise(struct kunit *test, int irq_nr);

void panthor_kunit_helper_irq_rawstat_set(struct kunit *test,
					int irq_id, u32 val, u32 mask);

#endif /* __PANTHOR_KUNIT_H__ */
