// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "tests/panthor_kunit_helpers.h"

#define CSG_QUEUE_SIZE 4096
#define CSG_GPU_SUSPEND_INFO_SUSPENDED_MASK BIT(0)

static struct panthor_fw_csg_iface *ifaces;

static bool *group_unrecoverable;

struct panthor_mock_sched_data {
	struct panthor_device *ptdev;
	struct panthor_scheduler sched;
	struct panthor_csg_slot *slots;
	struct panthor_group *groups;
	struct panthor_fw_csg_output_iface *output;
	struct panthor_file *pfile;
};

/**
 * panthor_mock_sched_am_group_create - create a dummy panthor_group
 *
 * This function does not populate any properties that are expected to be passed
 * from the drm_panthor_group_create args. It also does not set up any of the
 * event fds as it does not need to communicate with the userspace.
 * It provides the bare minimum to test panthor_group functionality.
 *
 * @test: Kunit test context
 * @pfile: Pointer to struct panthor_file.
 * @vm_id: 'userspace' VM ID
 * @queues_count: number of queues to allocate for the group.
 *
 * Return: Pointer to the dummy panthor_group.
 */
struct panthor_group *panthor_mock_sched_am_group_create(struct kunit *test,
							 struct panthor_file *pfile, int vm_id,
							 u32 queues_count)
{
	struct panthor_group_pool *gpool = pfile->groups;
	struct drm_panthor_queue_create *queue_args;
	struct panthor_group *group;
	int ret;

	queue_args = kunit_kcalloc(test, queues_count, sizeof(*queue_args), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, queue_args);

	for (int i = 0; i < queues_count; i++)
		queue_args[i].ringbuf_size = CSG_QUEUE_SIZE;

	struct drm_panthor_group_create group_args = {
		.queues = DRM_PANTHOR_OBJ_ARRAY(queues_count, queue_args),
		.flags = DRM_PANTHOR_GROUP_CREATE_USER_SUBMIT,
		.vm_id = vm_id,
		.eventfd_sync_update = -1,
		.eventfd_group_state = -1,
	};

	ret = panthor_group_create(pfile, &group_args, queue_args);
	KUNIT_ASSERT_EQ(test, ret, 0);

	group = xa_load(&gpool->xa, group_args.group_handle);

	return group;
}

KUNIT_DEFINE_ACTION_WRAPPER(sched_unplug_wrapper, panthor_sched_unplug, struct panthor_device *);

int panthor_mock_sched_am_init(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	int ret = 0;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ptdev->fw);

	ret = panthor_sched_init(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return kunit_add_action_or_reset(test, sched_unplug_wrapper, ptdev);
}


static struct panthor_fw_csg_iface *
test_panthor_fw_get_csg_iface(struct panthor_device *ptdev_ptr, u32 csg_slot)
{
	return &ifaces[csg_slot];
}

static void test_panthor_am_sched_process_protm_events(struct panthor_device *ptdev)
{
	/* do nothing */
}

static void test_mark_group_terminated(struct panthor_group *group)
{
	/* do nothing */
}

static void test_mark_group_suspended(struct panthor_group *group)
{
	/* do nothing */
}

static void test_mark_group_unrecoverable(struct panthor_group *group)
{
	group_unrecoverable[group->csg_id] = true;
}

static int test_panthor_pm_mark_no_resume_start(struct panthor_device *ptdev)
{
	atomic_inc(&ptdev->pm.no_resume);

	return 0;
}

static int test_panthor_fw_gpu_suspend(struct panthor_device *ptdev)
{
	return -ENODEV;
}

static int test_panthor_gpu_flush_caches(struct panthor_device *ptdev, u32 l2, u32 lsc,
				  u32 other)
{
	return 0;
}

void set_suspend_info(struct panthor_mock_sched_data *ctx, u32 csg_id)
{
	ctx->output[csg_id].gpu_suspend_info |=
		CSG_GPU_SUSPEND_INFO_SUSPENDED_MASK;
}

static void gpu_lost_deactivate_static_stub_helper(void *ctx)
{
	kunit_deactivate_static_stub(ctx, mark_group_terminated);
	kunit_deactivate_static_stub(ctx, mark_group_suspended);
	kunit_deactivate_static_stub(ctx, mark_group_unrecoverable);
	kunit_deactivate_static_stub(ctx, panthor_gpu_flush_caches);
	kunit_deactivate_static_stub(ctx, panthor_pm_mark_no_resume_start);
	kunit_deactivate_static_stub(ctx, panthor_fw_gpu_suspend);
	kunit_deactivate_static_stub(ctx, panthor_fw_get_csg_iface);
	kunit_deactivate_static_stub(ctx, panthor_am_sched_process_protm_events);
}

int panthor_gpu_lost_mock_sched_init(struct kunit *test, u32 num_groups)
{
	struct panthor_kunit_context *kunit_ctx;
	struct panthor_mock_sched_data *ctx =
		kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	ctx->groups = kunit_kzalloc(
		test, sizeof(struct panthor_group) * num_groups, GFP_KERNEL);
	ctx->slots = kunit_kzalloc(
		test, sizeof(struct panthor_csg_slot) * num_groups, GFP_KERNEL);
	ctx->output = kunit_kzalloc(
		test, sizeof(struct panthor_fw_csg_output_iface) * num_groups,
		GFP_KERNEL);
	ctx->pfile = kunit_kzalloc(
		test, sizeof(struct panthor_file) * num_groups, GFP_KERNEL);
	group_unrecoverable =
		kunit_kzalloc(test, sizeof(bool) * num_groups, GFP_KERNEL);
	ifaces = kunit_kzalloc(test,
			       sizeof(struct panthor_fw_csg_iface) * num_groups,
			       GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ctx);

	kunit_ctx = (struct panthor_kunit_context *)test->priv;

	ctx->ptdev = panthor_kunit_helper_get_ptdev(test);
	ctx->ptdev->scheduler = &ctx->sched;
	ctx->sched.csg_slot_count = num_groups;
	ctx->sched.csg_slots = ctx->slots;
	mutex_init(&ctx->sched.lock);

	kunit_activate_static_stub(test, mark_group_terminated,
				   test_mark_group_terminated);
	kunit_activate_static_stub(test, mark_group_suspended,
				   test_mark_group_suspended);
	kunit_activate_static_stub(test, mark_group_unrecoverable,
				   test_mark_group_unrecoverable);
	kunit_activate_static_stub(test, panthor_gpu_flush_caches,
				   test_panthor_gpu_flush_caches);
	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);
	kunit_activate_static_stub(test, panthor_fw_gpu_suspend,
				   test_panthor_fw_gpu_suspend);
	kunit_activate_static_stub(test, panthor_fw_get_csg_iface,
				   test_panthor_fw_get_csg_iface);
	kunit_activate_static_stub(test, panthor_am_sched_process_protm_events,
				   test_panthor_am_sched_process_protm_events);
	kunit_add_action(test, gpu_lost_deactivate_static_stub_helper, test);

	for (int i = 0; i < num_groups; i++) {
		struct panthor_group *grp = &ctx->groups[i];
		struct panthor_csg_slot *slot = &ctx->slots[i];
		struct panthor_fw_csg_iface *iface = &ifaces[i];
		struct panthor_file *grp_pfile = &ctx->pfile[i];

		iface->output = &ctx->output[i];

		kref_init(&grp->refcount);
		grp->csg_id = i;
		grp->doorbell_id = i;
		grp->state = PANTHOR_CS_GROUP_ACTIVE;
		grp->pfile = grp_pfile;
		grp->ptdev = ctx->ptdev;

		slot->group = grp;
		set_bit(i, ctx->sched.csg_slot_inuse_mask);
		ctx->sched.used_csg_slot_count++;
	}

	kunit_ctx->sched_data = ctx;
	kunit_ctx->test_ctx = group_unrecoverable;
	return 0;
}
