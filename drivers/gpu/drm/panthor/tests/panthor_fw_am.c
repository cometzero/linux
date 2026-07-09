// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include <linux/cleanup.h>

#include "tests/panthor_kunit_helpers.h"

static int fw_am_test_init(struct kunit *test)
{
	int ret;

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_mock_hw_bind_to_gpu_id(test, AM_GPU_ID);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

static void update_csg_request(struct kunit *test, u32 csg_id, u32 req_val, u32 req_mask)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_am_fw_csg_iface *csg_iface;

	csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, csg_iface);

	panthor_fw_update_reqs(ptdev->fw_cs_iface_lock, csg_iface, req, req_val,
			       req_mask);
}

static void glb_doorbell_on_write(struct kunit *test, u32 reg, u32 val)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_am_fw_global_iface *glb_iface = panthor_am_fw_get_glb_iface(ptdev);
	u64 blk_db_req = READ_ONCE(glb_iface->input->csg_blk_db_req);
	u64 blk_db_ack = READ_ONCE(glb_iface->output->csg_blk_db_ack);
	u64 blk_db_xreq = blk_db_req ^ blk_db_ack;
	int blk;

	for_each_set_bit(blk, (unsigned long *)&blk_db_xreq, 64) {
		u64 db_req = READ_ONCE(glb_iface->input->csg_db_req[blk]);
		u64 db_ack = READ_ONCE(glb_iface->output->csg_db_ack[blk]);
		u64 db_xreq = db_req ^ db_ack;
		int blk_id;

		kunit_info(test, "blk_db_xreq=0x%llx, blk=%d", blk_db_xreq, blk);

		for_each_set_bit(blk_id, (unsigned long *)&db_xreq, 64) {
			struct panthor_am_fw_csg_iface *csg_iface;
			int csg_id = (blk << 6) + blk_id;
			u32 req;

			kunit_info(test, "db_xreq=0x%llx, blk_id=%d, csg_id=%d", db_xreq, blk_id,
				   csg_id);

			csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);
			req = READ_ONCE(csg_iface->input->req);
			SET_CONST_U32(&csg_iface->output->ack, req);
		}
		SET_CONST_U64(&glb_iface->output->csg_db_ack[blk], db_req);
	}
	SET_CONST_U64(&glb_iface->output->csg_blk_db_ack, blk_db_req);
}

/**
 * panthor_am_fw_test_csg_request - Test db_mask is set correctly and request can be acked.
 *
 * The purpose of this test is to validate that:
 * - csg iface is properly allocated
 * - panthor_fw_update_reqs updates() the request correctly
 * - panthor_am_fw_update_glb_page_for_csg_db() updates the correct bits for a particular csg_id
 *
 * @test: Currently running kunit test.
 */
static void panthor_am_fw_test_csg_request(struct kunit *test)
{
#define KUNIT_MAX_CSG 128
#define KUNIT_MAX_CS 1
#define KUNIT_CSG_TEST_COUNT 8
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_am_fw_csg_iface *csg_iface;
	DECLARE_BITMAP(csg_mask, KUNIT_MAX_CSG);
	u32 csg_id;
	u32 req, ack;
	int ret = 0;
	struct panthor_kernel_bo *iface_kbo[KUNIT_CSG_TEST_COUNT];

	bitmap_clear(csg_mask, 0, KUNIT_MAX_CSG);

	ret = panthor_mock_fw_am_init(test, KUNIT_MAX_CSG, KUNIT_MAX_CS);
	KUNIT_ASSERT_EQ(test, ret, 0);

	panthor_kunit_helper_set_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 0,
						   glb_doorbell_on_write);

	/* set up mask to test */
	for (int i = 0; i < KUNIT_CSG_TEST_COUNT; i++) {
		csg_id = (i * (KUNIT_MAX_CSG / KUNIT_CSG_TEST_COUNT)) % KUNIT_MAX_CSG;
		set_bit(csg_id, csg_mask);
		iface_kbo[i] = panthor_am_fw_alloc_csg_iface_mem(ptdev);
		panthor_am_fw_map_csg_iface_mem(ptdev, iface_kbo[i], csg_id);
	}

	kunit_info(test, "csg_mask = %*pb", KUNIT_MAX_CSG, csg_mask);

	/* test serial requests */
	for_each_set_bit(csg_id, csg_mask, KUNIT_MAX_CSG) {
		update_csg_request(test, csg_id, CSG_STATE_START, CSG_STATE_MASK);
		panthor_am_fw_ring_csg_doorbells(ptdev, csg_id);

		csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);
		req = READ_ONCE(csg_iface->input->req);
		ack = READ_ONCE(csg_iface->output->ack);
		KUNIT_ASSERT_EQ(test, req, ack);
	}

	/* test parallel requests */
	for_each_set_bit(csg_id, csg_mask, KUNIT_MAX_CSG) {
		update_csg_request(test, csg_id, CSG_STATE_START, CSG_STATE_MASK);
		panthor_am_fw_update_glb_page_for_csg_db(ptdev, csg_id);
	}
	gpu_write(ptdev, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 1);

	for_each_set_bit(csg_id, csg_mask, KUNIT_MAX_CSG) {
		csg_iface = panthor_am_fw_get_csg_iface(ptdev, csg_id);

		req = READ_ONCE(csg_iface->input->req);
		ack = READ_ONCE(csg_iface->output->ack);
		KUNIT_ASSERT_EQ(test, req, ack);

		panthor_am_fw_unmap_csg_iface_mem(ptdev, csg_id);
	}

	for (int i = 0; i < KUNIT_CSG_TEST_COUNT; i++)
		panthor_kernel_bo_destroy(iface_kbo[i]);

#undef KUNIT_MAX_CSG
#undef KUNIT_MAX_CS
#undef KUNIT_CSG_TEST_COUNT
}

static struct kunit_case fw_am_tests[] = {
	KUNIT_CASE(panthor_am_fw_test_csg_request),
	{ /* SENTINEL */ },
};

static struct kunit_suite fw_am_test_suite = {
	.name = "panthor_am_fw_test",
	.test_cases = fw_am_tests,
	.init = fw_am_test_init,
};

kunit_test_suite(fw_am_test_suite);
