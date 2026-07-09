// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "tests/panthor_kunit_helpers.h"

#define MAX_CSG 1
#define MAX_CS 1

struct panthor_mock_fw_csf_data {
	u32 max_csg;
	u32 max_cs_per_csg;
};

static struct panthor_mock_fw_csf_data *get_mock_fw_data(struct kunit *test)
{
	struct panthor_kunit_context *ctx;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, test->priv);
	ctx = (typeof(ctx))test->priv;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->csf_fw);
	return ctx->csf_fw;
}

static void set_mock_fw_data(struct kunit *test,
			     struct panthor_mock_fw_csf_data *fw_data)
{
	struct panthor_kunit_context *ctx;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, test->priv);
	ctx = (typeof(ctx))test->priv;

	ctx->csf_fw = fw_data;
}

static void panthor_mock_fw_csf_init_cs_ifaces(struct kunit *test, u32 csg_id, u32 cs_id)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_fw_cs_iface *cs_iface = panthor_fw_get_cs_iface(ptdev, csg_id, cs_id);

	struct panthor_fw_cs_control_iface *cs_control = kunit_kzalloc(test,
								       sizeof(*cs_control),
								       GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cs_control);
	cs_iface->control = cs_control;

	struct panthor_fw_cs_input_iface *cs_input = kunit_kzalloc(test,
								   sizeof(*cs_input),
								   GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cs_input);
	cs_iface->input = cs_input;

	struct panthor_fw_cs_output_iface *cs_output = kunit_kzalloc(test,
								     sizeof(*cs_output),
								     GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cs_output);
	cs_iface->output = cs_output;
}

static void panthor_mock_fw_csf_init_csg_ifaces(struct kunit *test, u32 csg_id)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_fw_csg_iface *csg_iface = panthor_fw_get_csg_iface(ptdev, csg_id);
	struct panthor_mock_fw_csf_data *fw_data = get_mock_fw_data(test);

	struct panthor_fw_csg_control_iface *csg_control = kunit_kzalloc(test,
									 sizeof(*csg_control),
									 GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, csg_control);
	csg_iface->control = csg_control;

	/* Default values for CSG_CONTROL */
	csg_control->stream_num = fw_data->max_cs_per_csg;

	struct panthor_fw_csg_input_iface *csg_input = kunit_kzalloc(test,
								     sizeof(*csg_input),
								     GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, csg_input);
	csg_iface->input = csg_input;

	struct panthor_fw_csg_output_iface *csg_output = kunit_kzalloc(test,
								       sizeof(*csg_output),
								       GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, csg_output);
	csg_iface->output = csg_output;

	for (int i = 0; i < csg_iface->control->stream_num; i++)
		panthor_mock_fw_csf_init_cs_ifaces(test, csg_id, i);
}

static void panthor_mock_fw_csf_init_glb_ifaces(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_mock_fw_csf_data *fw_data = get_mock_fw_data(test);
	struct panthor_fw_global_iface *glb_iface;
	struct panthor_fw_global_control_iface *control;
	struct panthor_fw_global_input_iface *input;
	struct panthor_fw_global_output_iface *output;
	struct panthor_fw_iface *fw_iface;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ptdev->fw);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ptdev->fw->iface);
	fw_iface = ptdev->fw->iface;
	glb_iface = &fw_iface->global;

	control = kunit_kzalloc(test, sizeof(*control), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, control);
	glb_iface->control = control;

	/* Default values for GLB_CONTROL */
	control->group_num = fw_data->max_csg;

	input = kunit_kzalloc(test, sizeof(*input), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, input);
	glb_iface->input = input;

	output = kunit_kzalloc(test, sizeof(*output), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, output);
	glb_iface->output = output;

	for (int i = 0; i < glb_iface->control->group_num; i++)
		panthor_mock_fw_csf_init_csg_ifaces(test, i);
}

int panthor_mock_fw_csf_init(struct kunit *test, u32 max_csg, u32 max_cs_per_csg)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_mock_fw_csf_data *fw_data;
	struct panthor_fw_iface *fw_iface;
	struct panthor_fw *fw;

	fw_data = kunit_kzalloc(test, sizeof(*fw_data), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw_data);
	fw_data->max_csg = max_csg;
	fw_data->max_cs_per_csg = max_cs_per_csg;
	set_mock_fw_data(test, fw_data);

	/* Allocate panthor_fw */
	fw = kunit_kzalloc(test, sizeof(*fw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw);
	ptdev->fw = fw;

	fw_iface = drmm_kzalloc(&ptdev->base, sizeof(*fw_iface), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, fw_iface);
	fw->iface = fw_iface;

	panthor_csf_fw_init_iface_ops(ptdev);
	/* init ifaces */
	panthor_mock_fw_csf_init_glb_ifaces(test);

	return 0;
}
