// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "tests/panthor_kunit_helpers.h"

#define MAX_CSG 1
#define MAX_CS 1

struct panthor_mock_fw_am_data {
	u32 max_csg;
	u32 max_cs_per_csg;
};

static struct panthor_mock_fw_am_data *get_mock_fw_data(struct kunit *test)
{
	struct panthor_kunit_context *ctx;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, test->priv);
	ctx = (typeof(ctx))test->priv;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->am_fw);
	return ctx->am_fw;
}

static void set_mock_fw_data(struct kunit *test,
			     struct panthor_mock_fw_am_data *fw_data)
{
	struct panthor_kunit_context *ctx;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, test->priv);
	ctx = (typeof(ctx))test->priv;

	ctx->am_fw = fw_data;
}

KUNIT_DEFINE_ACTION_WRAPPER(fw_vm_put_wrapper, panthor_vm_put, struct panthor_vm *);
KUNIT_DEFINE_ACTION_WRAPPER(fw_kbo_destroy_wrapper, panthor_kernel_bo_destroy,
			    struct panthor_kernel_bo *);

static void panthor_mock_fw_am_init_csg_iface(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	struct panthor_am_fw_iface *fw_iface =
				(struct panthor_am_fw_iface *)ptdev->fw->iface;

	fw_iface->csgs = kunit_kcalloc(test, glb_iface->control->group_num,
					      sizeof(*fw_iface->csgs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw_iface->csgs);
}

static void panthor_mock_fw_am_init_csg_set_iface(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_am_fw_iface *fw_iface =
				(struct panthor_am_fw_iface *)ptdev->fw->iface;
	int ret;

	ret = panthor_am_fw_init_csg_set_iface(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kunit_add_action_or_reset(test, fw_kbo_destroy_wrapper, fw_iface->csg_set_kbo);
}

static void panthor_mock_fw_am_init_csg_set_priv(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_am_fw_iface *fw_iface =
				(struct panthor_am_fw_iface *)ptdev->fw->iface;
	int ret;

	ret = panthor_am_fw_init_csg_set_priv(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kunit_add_action_or_reset(test, fw_kbo_destroy_wrapper, fw_iface->csg_set_priv_kbo);
}

static void panthor_mock_fw_am_init_ifaces(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_mock_fw_am_data *fw_data = get_mock_fw_data(test);
	struct panthor_am_fw_global_iface *glb_iface;
	struct panthor_am_fw_global_control_iface *control;
	struct panthor_am_fw_global_input_iface *input;
	struct panthor_am_fw_global_output_iface *output;
	struct panthor_am_fw_iface *fw_iface =
				(struct panthor_am_fw_iface *)ptdev->fw->iface;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ptdev->fw);
	glb_iface = &fw_iface->global;
	mutex_init(&glb_iface->input_idle_timer.lock);

	spin_lock_init(&ptdev->fw_glb_iface_lock);

	control = kunit_kzalloc(test, sizeof(*control), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, control);
	glb_iface->control = control;

	/* Default values for GLB_CONTROL */
	control->group_num = fw_data->max_csg;
	control->cs_num = fw_data->max_cs_per_csg;

	control->version = 0x281000000;
	control->features = 0x10;
	control->cs_features = 0x7107f;
	control->instr_features = 0x71;
	control->perfcnt_features = 0x2;
	control->perfcnt_size = 0x8;

	control->input_va = 0x4001000;
	control->input_size = 0x1000;
	control->output_va = 0x4002000;
	control->output_size = 0x1000;
	control->user_output_va = 0x4003000;
	control->user_output_size = 0x40;
	control->csg_cs_input_array_va = 0x18000000;
	control->csg_cs_input_array_elem_size = 0x500;
	control->csg_cs_input_array_elem_stride = 0x4000;
	control->csg_cs_output_array_va = 0x1c000000;
	control->csg_cs_output_array_elem_size = 0x900;
	control->csg_cs_output_array_elem_stride = 0x4000;
	control->csg_user_input_array_va = 0x20000000;
	control->csg_user_input_array_elem_size = 0x200;
	control->csg_user_input_array_elem_stride = 0x4000;
	control->csg_user_output_array_va = 0x24000000;
	control->csg_user_output_array_elem_size = 0x200;
	control->csg_user_output_array_elem_stride = 0x4000;
	control->csg_priv_buf_array_va = 0x10000000;
	control->csg_priv_buf_array_elem_size = 0x6720;
	control->csg_priv_buf_array_elem_stride = 0x8000;
	control->csg_priv_hw_buf_array_va = 0x50000000;
	control->csg_priv_hw_buf_array_elem_size = 0x4040;
	control->csg_priv_hw_buf_array_elem_stride = 0x8000;
	control->csg_protm_priv_buf_array_va = 0x70000000;
	control->csg_protm_priv_buf_array_elem_size = 0x6720;
	control->csg_protm_priv_buf_array_elem_stride = 0x8000;
	control->csg_protm_priv_hw_buf_array_va = 0x60000000;
	control->csg_protm_priv_hw_buf_array_elem_size = 0x4040;
	control->csg_protm_priv_hw_buf_array_elem_stride = 0x8000;
	control->csg_set_input_array_va = 0x28000000;
	control->csg_set_input_array_elem_size = 0x40;
	control->csg_set_input_array_elem_stride = 0x40;
	control->csg_set_priv_array_va = 0x30400000;
	control->csg_set_priv_array_elem_size = 0x18;
	control->csg_set_priv_array_elem_stride = 0x18;
	control->glb_ctx_input_array_va = 0x28040000;
	control->glb_ctx_input_array_elem_size = 0x104;
	control->glb_ctx_input_array_elem_stride = 0x4000;
	control->glb_ctx_priv_array_va = 0x30000000;
	control->glb_ctx_priv_array_elem_size = 0x110;
	control->glb_ctx_priv_array_elem_stride = 0x4000;

	/* Ideally should be driven off glb_iface->control->input_size */
	input = kunit_kzalloc(test, sizeof(*input), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input);
	glb_iface->input = input;

	/* Ideally should be driven off glb_iface->control->output_size */
	output = kunit_kzalloc(test, sizeof(*output), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, output);
	glb_iface->output = output;

	spin_lock_init(&ptdev->fw_cs_iface_lock);

	panthor_mock_fw_am_init_csg_iface(test);
	panthor_mock_fw_am_init_csg_set_iface(test);
	panthor_mock_fw_am_init_csg_set_priv(test);
}

int panthor_mock_fw_am_init(struct kunit *test, u32 max_csg, u32 max_cs_per_csg)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_mock_fw_am_data *fw_data;
	struct panthor_fw *fw;
	struct panthor_am_fw_iface *fw_iface;
	int ret = 0;

	if (!ptdev->mmu)
		KUNIT_ASSERT_EQ(test, panthor_mock_mmu_init(test), 0);

	fw_data = kunit_kzalloc(test, sizeof(*fw_data), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw_data);
	fw_data->max_csg = max_csg;
	fw_data->max_cs_per_csg = max_cs_per_csg;
	set_mock_fw_data(test, fw_data);

	/* Allocate panthor_fw */
	fw = kunit_kzalloc(test, sizeof(*fw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw);
	ptdev->fw = fw;

	fw_iface = kunit_kzalloc(test, sizeof(*fw_iface), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw_iface);
	ptdev->fw->iface = fw_iface;

	panthor_am_fw_init_iface_ops(ptdev);

	fw->vm = panthor_vm_create(ptdev, true,
				   0, SZ_4G,
				   CSF_MCU_SHARED_REGION_START,
				   CSF_MCU_SHARED_REGION_SIZE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw->vm);

	/* init ifaces */
	panthor_mock_fw_am_init_ifaces(test);

	/* Allocate dummy kbo */
	fw->dummy_csg_priv_kbo = panthor_kernel_bo_create(ptdev,
							 panthor_fw_vm(ptdev), PAGE_SIZE,
							 DRM_PANTHOR_BO_NO_MMAP,
							 DRM_PANTHOR_KBO_SKIP_GPU_MAP,
							 0, 0,
							 "csg_private_dummy_page");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw->dummy_csg_priv_kbo);

	ret = kunit_add_action_or_reset(test, fw_kbo_destroy_wrapper, fw->dummy_csg_priv_kbo);
	if (ret)
		return ret;

	return kunit_add_action_or_reset(test, fw_vm_put_wrapper, fw->vm);
}
