// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */


#include <kunit/test.h>

#include <linux/irq.h>

#include "tests/panthor_kunit_helpers.h"

#define TEST_NR_CSGS 2
#define TEST_NR_QUEUES 1
#define JOB_IRQ_STAT_CSGS 0x1

#define panthor_fw_toggle_ack64(__iface, __in_reg, __out_reg, __mask) \
	do { \
		u64 __cur_val, __new_val, __in_val; \
		__cur_val = READ_ONCE((__iface)->output->__out_reg); \
		__in_val = READ_ONCE((__iface)->input->__in_reg); \
		__new_val = ((__in_val ^ (__mask)) & (__mask)) | (__cur_val & ~(__mask)); \
		SET_CONST_U64(&(__iface)->output->__out_reg, __new_val); \
	} while (0)

struct sched_am_test_data {
	struct panthor_file *pfile;
	struct panthor_group *group;
	int vm_id;
	int irq;
};

struct write_req {
	struct list_head node;
	u32 reg;
	u32 val;
};

static struct list_head write_reqs_list = LIST_HEAD_INIT(write_reqs_list);

static irqreturn_t job_irq_handler(int irq, void *dev_id);
static void glb_doorbell_on_write(struct kunit *test, u32 reg, u32 val);

static void group_put_and_flush_release_work(void *data)
{
	struct panthor_group *group = data;

	group_put(group);
	panthor_mock_drv_drain_cleanup();
}

static void mark_fw_gpu_suspended(void *data)
{
	struct panthor_device *ptdev = data;
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	SET_CONST_U32(&glb_iface->output->ack, GLB_STATE(GLB_STATE_SUSPEND));
}

static int sched_am_test_init(struct kunit *test)
{
	struct panthor_kunit_context *ctx;
	struct sched_am_test_data *priv;
	int ret;
	struct panthor_irq_config irq_config = {
		.handler = job_irq_handler,
		.regs.clear = JOB_CONTROL_BASE + JOB_INT_CLEAR,
		.regs.rawstat = JOB_CONTROL_BASE + JOB_INT_RAWSTAT,
		.regs.status = JOB_CONTROL_BASE + JOB_INT_STAT,
		.regs.mask = JOB_CONTROL_BASE + JOB_INT_MASK,
	};

	panthor_kunit_context_init(test);

	priv = kunit_kzalloc(test, sizeof(*priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ctx = (typeof(ctx))test->priv;

	ret = panthor_mock_hw_bind_to_gpu_id(test, AM_GPU_ID);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_mock_fw_am_init(test, TEST_NR_CSGS, TEST_NR_QUEUES);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = panthor_mock_sched_am_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	panthor_kunit_helper_irq_init(test, 1);
	irq_config.userdata = test;
	priv->irq = panthor_kunit_helper_irq_register_handler(test, &irq_config);

	panthor_kunit_helper_set_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 0,
						   glb_doorbell_on_write);

	priv->pfile = panthor_kunit_helper_alloc_pfile(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv->pfile);

	priv->vm_id = panthor_kunit_helper_create_vm_id(test, priv->pfile);
	KUNIT_ASSERT_GE(test, priv->vm_id, 0);

	priv->group =
		panthor_mock_sched_am_group_create(test, priv->pfile, priv->vm_id, TEST_NR_QUEUES);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, priv->group);

	ctx->priv = priv;

	return 0;
}

static irqreturn_t job_irq_handler(int irq, void *dev_id)
{
	struct kunit *test = (typeof(test))dev_id;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	u32 status = gpu_read(ptdev, JOB_IRQ_REG(ptdev, JOB_INT_STAT));

	kunit_info(test, "job_irq_status=0x%x", status);

	panthor_sched_report_fw_events(ptdev, status);

	return IRQ_HANDLED;
}

static void glb_doorbell_on_write_enqueue_reqs(struct kunit *test, u32 reg, u32 val)
{
	struct write_req *req;

	req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, req);

	INIT_LIST_HEAD(&req->node);
	req->reg = reg;
	req->val = val;
	list_add_tail(&req->node, &write_reqs_list);
	kunit_info(test, "enqueue write request reg=0x%x, val=0x%x", reg, val);
}

static void dequeue_write_reqs(struct kunit *test)
{
	struct write_req *req, *tmp;

	list_for_each_entry_safe(req, tmp, &write_reqs_list, node) {
		kunit_info(test, "dequeue write request reg=0x%x, val=0x%x", req->reg, req->val);
		glb_doorbell_on_write(test, req->reg, req->val);
		list_del(&req->node);
		kunit_kfree(test, req);
	}
}

static void glb_doorbell_on_write(struct kunit *test, u32 reg, u32 val)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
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
			struct panthor_fw_csg_iface *csg_iface;
			int csg_id = (blk << 6) + blk_id;
			u32 req;

			kunit_info(test, "db_xreq=0x%llx, blk_id=%d, csg_id=%d", db_xreq, blk_id,
				   csg_id);

			csg_iface = panthor_fw_get_csg_iface(ptdev, csg_id);
			req = READ_ONCE(csg_iface->input->req);
			SET_CONST_U32(&csg_iface->output->ack, req);
		}
		SET_CONST_U64(&glb_iface->output->csg_db_ack[blk], db_req);
		panthor_fw_toggle_ack64(glb_iface, csg_irq_ack[blk], csg_irq_req[blk], db_xreq);
		kunit_info(test, "csg_irq_ack[%d]=0x%llx, csg_irq_req[%d]=0x%llx", blk,
			   READ_ONCE(glb_iface->input->csg_irq_ack[blk]), blk,
			   READ_ONCE(glb_iface->output->csg_irq_req[blk]));
	}
	SET_CONST_U64(&glb_iface->output->csg_blk_db_ack, blk_db_req);
	panthor_fw_toggle_ack64(glb_iface, csg_blk_irq_ack, csg_blk_irq_req, blk_db_xreq);
	kunit_info(test, "csg_blk_irq_ack=0x%llx, csg_blk_irq_req=0x%llx",
		   READ_ONCE(glb_iface->input->csg_blk_irq_ack),
		   READ_ONCE(glb_iface->output->csg_blk_irq_req));

	panthor_kunit_helper_reg_set(test, JOB_IRQ_REG(ptdev, JOB_INT_STAT), JOB_IRQ_STAT_CSGS);
	panthor_kunit_helper_irq_raise(test, priv->irq);
}

static bool check_group_state_eq(struct kunit *test, struct panthor_group *group,
			      enum panthor_group_state state)
{
	kunit_info(test, "group->state=%d", group->state);

	return group->state == state;
}

static bool sched_group_state_changed(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	int csg_id = READ_ONCE(group->csg_id);

	if (csg_id < 0)
		return true;

	if (!csg_slot_has_pending_request(sched, csg_id))
		return true;

	return false;
}

static int sched_group_wait_state_change(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;
	int ret;

	lockdep_assert_held(&sched->lock);

	mutex_unlock(&sched->lock);
	ret = wait_event_timeout(sched->sched_waitqueue,
				 sched_group_state_changed(group),
				 msecs_to_jiffies(CSG_SUSPEND_TIMEOUT_MS));
	mutex_lock(&sched->lock);

	return ret ? 0 : -ETIMEDOUT;
}

static int sched_stop_group_sync(struct panthor_group *group, bool term)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;

	lockdep_assert_held(&sched->lock);

recheck:
	switch (group->state) {
	case PANTHOR_CS_GROUP_STARTING:
	case PANTHOR_CS_GROUP_RESUMING:
		if (sched_group_wait_state_change(group))
			return -ETIMEDOUT;
		goto recheck;
	case PANTHOR_CS_GROUP_ACTIVE:
		panthor_stop_group(group, term);
		fallthrough;
	case PANTHOR_CS_GROUP_SUSPENDING:
	case PANTHOR_CS_GROUP_TERMINATING:
		if (sched_group_wait_state_change(group))
			return -ETIMEDOUT;
		goto recheck;
	case PANTHOR_CS_GROUP_SUSPENDED:
	case PANTHOR_CS_GROUP_TERMINATED:
		return 0;
	default:
		drm_WARN(&ptdev->base, 1, "Unexpected state for the group (%u)", group->state);
		return -EINVAL;
	}
}

static u32 sched_get_suspend_size(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	struct panthor_am_fw_global_iface *glb_iface =
		panthor_am_fw_get_glb_iface(ptdev);
	u32 aligned_fw_priv_elem_size, aligned_hw_priv_elem_size;

	aligned_fw_priv_elem_size =
		ALIGN(glb_iface->control->csg_priv_buf_array_elem_size,
		      panthor_vm_page_size(fw_vm));
	aligned_hw_priv_elem_size =
		ALIGN(glb_iface->control->csg_priv_hw_buf_array_elem_size,
		      panthor_vm_page_size(fw_vm));

	return aligned_fw_priv_elem_size + aligned_hw_priv_elem_size;
}

static void sched_group_prevent_resume(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;

	lockdep_assert_held(&sched->lock);

	group->keep_suspended = true;
}

static void sched_group_allow_resume(struct panthor_group *group)
{
	struct panthor_device *ptdev = group->ptdev;
	struct panthor_scheduler *sched = ptdev->scheduler;

	lockdep_assert_held(&sched->lock);

	group->keep_suspended = false;
	if (sched->pm.has_ref)
		panthor_sched_queue_tick(sched, 0);
}

static int sched_suspend_copy_state(struct panthor_file *pfile, u32 group_handle,
				     struct drm_gem_object *dst_obj)
{
	struct panthor_device *ptdev = pfile->ptdev;
	struct panthor_group_pool *gpool = pfile->groups;
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group __free(group_put) = NULL;
	struct panthor_kernel_bo *suspend_buf;
	struct iosys_map dst_map;
	u32 suspend_size = 0;
	int ret = 0;

	group = group_from_handle(gpool, group_handle);
	if (!group) {
		drm_err(&ptdev->base, "Could not find group for handle %u", group_handle);
		return -EINVAL;
	}

	suspend_size = sched_get_suspend_size(group);

	/* Size of user allocated buffer must be enough to store suspend buffer */
	if (dst_obj->size < suspend_size) {
		drm_warn(&ptdev->base, "Need %u bytes for suspend buffer, got %zu",
			suspend_size, dst_obj->size);
		return -EINVAL;
	}

	ret = panthor_device_resume_and_get(ptdev);
	if (ret) {
		drm_err(&ptdev->base, "Failed to resume device: %d", ret);
		return ret;
	}

	mutex_lock(&sched->lock);

	sched_group_prevent_resume(group);
	ret = sched_stop_group_sync(group, false);
	if (ret)
		goto allow_resume;

	/* After suspending flush caches to sync the suspend buffer memory */
	if (panthor_gpu_flush_caches(ptdev, CACHE_CLEAN, CACHE_CLEAN, 0x0) != 0)
		drm_warn(
			&ptdev->base,
			"Failed to flush L2 caches, content of suspend buffer might be inconsistent");

	suspend_buf = group->suspend_buf;
	ret = panthor_kernel_bo_vmap(suspend_buf);
	if (ret)
		goto allow_resume;

	ret = drm_gem_vmap(dst_obj, &dst_map);
	if (ret) {
		drm_err(&ptdev->base, "Failed to map destination BO");
	} else {
		memcpy(dst_map.vaddr, suspend_buf->kmap, suspend_size);
		drm_gem_vunmap(dst_obj, &dst_map);
	}

	panthor_kernel_bo_vunmap(suspend_buf);

allow_resume:
	sched_group_allow_resume(group);
	mutex_unlock(&sched->lock);
	pm_runtime_mark_last_busy(ptdev->base.dev);
	pm_runtime_put_autosuspend(ptdev->base.dev);
	return ret;
}

/* Verify CS group create -> start -> suspend -> resume -> destroy lifecycle behaves correctly
 * using high level functions
 */
static void panthor_sched_am_test_group_lifecycle_suspend_resume_hl(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);
	struct panthor_vm *fw_vm = panthor_fw_vm(ptdev);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	struct panthor_kernel_bo *kbo;
	size_t size;
	u32 aligned_fw_priv_elem_size, aligned_hw_priv_elem_size;
	int ret = 0;

	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);
	kunit_activate_static_stub(test, panthor_gpu_flush_caches,
				   test_panthor_gpu_flush_caches);

	/* Check if group is created */
	KUNIT_ASSERT_EQ(test, list_empty(&sched->groups.idle[group->priority]), false);
	KUNIT_ASSERT_EQ(test, list_empty(&sched->groups.running[group->priority]), true);
	KUNIT_ASSERT_EQ(test, check_group_state_eq(test, group, PANTHOR_CS_GROUP_CREATED), true);

	/* Enable pm and set to active */
	ret = devm_pm_runtime_enable(ptdev->base.dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	atomic_set(&ptdev->pm.state, PANTHOR_DEVICE_PM_STATE_ACTIVE);

	/* Simulate DRM_IOCTL_PANTHOR_GROUP_KICK */
	panthor_sched_kick(priv->pfile, group->handle, 1);
	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_ACTIVE),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
	KUNIT_ASSERT_EQ(test, sched->groups.nr_runnable, 0);
	KUNIT_ASSERT_EQ(test, list_empty(&sched->groups.idle[group->priority]), true);
	KUNIT_ASSERT_EQ(test, list_empty(&sched->groups.running[group->priority]), false);

	/* Simulate DRM_IOCTL_PANTHOR_GROUP_SUSPEND */
	aligned_fw_priv_elem_size =
		ALIGN(glb_iface->control->csg_priv_buf_array_elem_size,
		      panthor_vm_page_size(fw_vm));
	aligned_hw_priv_elem_size =
		ALIGN(glb_iface->control->csg_priv_hw_buf_array_elem_size,
		      panthor_vm_page_size(fw_vm));
	size = aligned_fw_priv_elem_size + aligned_hw_priv_elem_size;
	kbo =  panthor_kernel_bo_create(ptdev, fw_vm, size, DRM_PANTHOR_BO_NO_MMAP, 0,
					DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC,
					PANTHOR_VM_KERNEL_AUTO_VA, "kbo");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, kbo);

	ret = sched_suspend_copy_state(priv->pfile, group->handle, kbo->obj);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, group->state, PANTHOR_CS_GROUP_SUSPENDED);

	/* Resume group */
	scoped_guard(mutex, &sched->lock) {
		/* move it to the runnable list */
		list_move_tail(&group->run_node, &sched->groups.runnable[group->priority]);
		sched->groups.nr_runnable++;

		ret = panthor_start_group(group);
		KUNIT_ASSERT_EQ(test, ret, 0);
		KUNIT_ASSERT_EQ(test,
				check_group_state_eq(test, group, PANTHOR_CS_GROUP_RESUMING),
				true);
	}

	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_ACTIVE),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);

	/* Simulate DRM_IOCTL_PANTHOR_GROUP_DESTROY */
	/* Increase group refcount to safely check its state and avoid group_release_work()
	 * execution which we would have to wait for before the test cleanup
	 */
	group_get(group);
	kunit_add_action_or_reset(test, group_put_and_flush_release_work, group);
	ret = panthor_group_destroy(priv->pfile, priv->group->handle);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_TERMINATED),
				 msecs_to_jiffies(CONFIG_DRM_PANTHOR_CSG_TERMINATE_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
}

/* Verify CS group create -> start -> suspend -> resume -> destroy lifecycle behaves correctly
 * using low level functions
 */
static void panthor_sched_am_test_group_lifecycle_suspend_resume_ll(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	int ret = 0;

	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);

	/* Check if group is created */
	KUNIT_ASSERT_EQ(test, list_empty(&sched->groups.idle[group->priority]), false);
	KUNIT_ASSERT_EQ(test, list_empty(&sched->groups.running[group->priority]), true);
	KUNIT_ASSERT_EQ(test, check_group_state_eq(test, group, PANTHOR_CS_GROUP_CREATED), true);

	/* Start group */
	scoped_guard(mutex, &sched->lock) {
		/* move it to the runnable list */
		list_move_tail(&group->run_node, &sched->groups.runnable[group->priority]);
		sched->groups.nr_runnable++;

		ret = panthor_start_group(group);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_ACTIVE),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
	KUNIT_ASSERT_EQ(test, sched->groups.nr_runnable, 0);
	KUNIT_ASSERT_EQ(test, list_empty(&sched->groups.idle[group->priority]), true);
	KUNIT_ASSERT_EQ(test, list_empty(&sched->groups.running[group->priority]), false);

	/* Suspend group */
	scoped_guard(mutex, &sched->lock) {
		ret = sched_stop_group_sync(group, false);
		KUNIT_ASSERT_EQ(test, ret, 0);
		KUNIT_ASSERT_EQ(test, group->state, PANTHOR_CS_GROUP_SUSPENDED);
	}

	/* Resume group */
	scoped_guard(mutex, &sched->lock) {
		/* move it to the runnable list */
		list_move_tail(&group->run_node, &sched->groups.runnable[group->priority]);
		sched->groups.nr_runnable++;

		ret = panthor_start_group(group);
		KUNIT_ASSERT_EQ(test, ret, 0);
		KUNIT_ASSERT_EQ(test,
				check_group_state_eq(test, group, PANTHOR_CS_GROUP_RESUMING),
				true);
	}

	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_ACTIVE),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);

	/* Destroy group */
	/* Increase group refcount to safely check its state and avoid group_release_work()
	 * execution which we would have to wait for before the test cleanup
	 */
	group_get(group);
	kunit_add_action_or_reset(test, group_put_and_flush_release_work, group);
	ret = panthor_group_destroy(priv->pfile, priv->group->handle);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_TERMINATED),
				 msecs_to_jiffies(CONFIG_DRM_PANTHOR_CSG_TERMINATE_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
}

/* Start a CS group and destroy it immediately */
static void panthor_sched_am_test_group_start_destroy_immediate(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	int ret = 0;

	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);

	scoped_guard(mutex, &sched->lock) {
		/* move it to the runnable list */
		list_move_tail(&group->run_node, &sched->groups.runnable[group->priority]);
		sched->groups.nr_runnable++;

		ret = panthor_start_group(group);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	/* Increase group refcount to avoid group_release_work() execution
	 * which we would have to wait for before the test cleanup
	 */
	group_get(group);
	kunit_add_action_or_reset(test, group_put_and_flush_release_work, group);
	ret = panthor_group_destroy(priv->pfile, priv->group->handle);
	KUNIT_ASSERT_EQ(test, ret, 0);

	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_TERMINATED),
				 msecs_to_jiffies(CONFIG_DRM_PANTHOR_CSG_TERMINATE_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
}

/* Start a CS group and suspend it immediately */
static void panthor_sched_am_test_group_start_suspend_immediate(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	int ret = 0;

	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);

	scoped_guard(mutex, &sched->lock) {
		/* move it to the runnable list */
		list_move_tail(&group->run_node, &sched->groups.runnable[group->priority]);
		sched->groups.nr_runnable++;

		ret = panthor_start_group(group);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	scoped_guard(mutex, &sched->lock) {
		/* Trigger group suspension */
		ret = sched_stop_group_sync(group, false);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_EQ(test, group->state, PANTHOR_CS_GROUP_SUSPENDED);
}

/* Attempt to start a CS group while FW is stopped */
static void panthor_sched_am_test_group_start_fw_stopped(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	int ret = 0;

	/*
	 * panthor_am_sched_unplug() skips panthor_fw_gpu_suspend() in KUnit
	 * builds, so mark the mock FW as suspended before teardown reaches
	 * handle_on_slot_group_destroy_after_suspend().
	 */
	kunit_add_action_or_reset(test, mark_fw_gpu_suspended, ptdev);

	/* Remove on_write callback to simulate FW unresponsiveness */
	panthor_kunit_helper_remove_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID));

	scoped_guard(mutex, &sched->lock) {
		/* move it to the runnable list */
		list_move_tail(&group->run_node, &sched->groups.runnable[group->priority]);
		sched->groups.nr_runnable++;

		ret = panthor_start_group(group);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_NE(test, group->state, PANTHOR_CS_GROUP_ACTIVE);
}

static int sched_am_test_panthor_fw_gpu_suspend(struct panthor_device *ptdev)
{
	struct panthor_fw_global_iface *glb_iface = panthor_fw_get_glb_iface(ptdev);

	SET_CONST_U32(&glb_iface->output->ack, GLB_STATE(GLB_STATE_SUSPEND));
	return 0;
}

/* Start a CS group and simulate YIELD_NOW */
static void panthor_sched_am_test_group_start_yield_now(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	struct panthor_fw_csg_iface *csg_iface;
	struct panthor_aw *aw;
	u32 window_status = 0;
	int ret = 0;

	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);
	kunit_activate_static_stub(test, panthor_fw_gpu_suspend,
				   sched_am_test_panthor_fw_gpu_suspend);
	kunit_activate_static_stub(test, panthor_gpu_flush_caches,
				   test_panthor_gpu_flush_caches);

	aw = drmm_kzalloc(&ptdev->base, sizeof(struct panthor_aw *), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, aw);
	ptdev->aw = aw;

	panthor_kunit_helper_window_status_open_set(test);
	window_status = (panthor_kunit_helper_reg_get(test, WINDOW_STATUS)
			& WINDOW_STATUS_WINDOW_OPEN);
	KUNIT_ASSERT_EQ(test, window_status, WINDOW_STATUS_WINDOW_OPEN);

	/* Enable pm and set to active */
	ret = devm_pm_runtime_enable(ptdev->base.dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	atomic_set(&ptdev->pm.state, PANTHOR_DEVICE_PM_STATE_ACTIVE);

	/* Simulate DRM_IOCTL_PANTHOR_GROUP_KICK */
	panthor_sched_kick(priv->pfile, group->handle, 1);
	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_ACTIVE),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
	/* Group's queue is not idle */
	KUNIT_ASSERT_EQ(test, group->idle_queues, 0);

	/* Suspend prepartation */
	csg_iface = panthor_fw_get_csg_iface(ptdev, group->csg_id);
	SET_CONST_U32(&csg_iface->output->gpu_suspend_info, CSG_GPU_SUSPEND_INFO_SUSPENDED_MASK);

	/* Check iter_trace_config has the same value as group->handle */
	KUNIT_EXPECT_EQ(test, csg_iface->input->iter_trace_config, group->handle);

	/* Disable FW */
	panthor_kunit_helper_remove_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID));

	/* YIELD_NOW -> Close Window */
	panthor_kunit_helper_reg_set(test, WINDOW_STATUS, 0);
	window_status = panthor_kunit_helper_reg_get(test, WINDOW_STATUS)
			& WINDOW_STATUS_WINDOW_OPEN;
	KUNIT_ASSERT_EQ(test, window_status, 0);

	/* Call suspend as a result of WINDOW_CLOSED interrupt from YIELD_NOW */
	ret = panthor_sched_suspend(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_TRUE(test, sched->suspended);

	/* Group state is still ACTIVE but queue is idle now */
	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_EQ(test, group->state, PANTHOR_CS_GROUP_ACTIVE);
	KUNIT_ASSERT_EQ(test, group->idle_queues, 1);

	/* restore FW */
	panthor_kunit_helper_set_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 0,
						   glb_doorbell_on_write);

	/* Open Window */
	panthor_kunit_helper_window_status_open_set(test);
	window_status = (panthor_kunit_helper_reg_get(test, WINDOW_STATUS)
			& WINDOW_STATUS_WINDOW_OPEN);
	KUNIT_ASSERT_EQ(test, window_status, WINDOW_STATUS_WINDOW_OPEN);

	/* Resume */
	panthor_sched_resume(ptdev);
	KUNIT_ASSERT_EQ(test, group->idle_queues, 1);
	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_TRUE(test, !sched->suspended);
}

/* Stop a CS group and simulate YIELD_NOW */
static void panthor_sched_am_test_group_stop_yield_now(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	struct panthor_aw *aw;
	u32 window_status = 0;
	int ret = 0;

	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);
	kunit_activate_static_stub(test, panthor_fw_gpu_suspend,
				   sched_am_test_panthor_fw_gpu_suspend);
	kunit_activate_static_stub(test, panthor_gpu_flush_caches,
				   test_panthor_gpu_flush_caches);

	aw = drmm_kzalloc(&ptdev->base, sizeof(struct panthor_aw *), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, aw);
	ptdev->aw = aw;

	panthor_kunit_helper_window_status_open_set(test);
	window_status = (panthor_kunit_helper_reg_get(test, WINDOW_STATUS)
			& WINDOW_STATUS_WINDOW_OPEN);
	KUNIT_ASSERT_EQ(test, window_status, WINDOW_STATUS_WINDOW_OPEN);

	/* Enable pm and set to active */
	ret = devm_pm_runtime_enable(ptdev->base.dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	atomic_set(&ptdev->pm.state, PANTHOR_DEVICE_PM_STATE_ACTIVE);

	/* Simulate DRM_IOCTL_PANTHOR_GROUP_KICK */
	panthor_sched_kick(priv->pfile, group->handle, 1);
	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_ACTIVE),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
	/* Group's queue is not idle */
	KUNIT_ASSERT_EQ(test, group->idle_queues, 0);
	KUNIT_ASSERT_EQ(test, sched->used_csg_slot_count, 1);

	/* Stop group */
	scoped_guard(mutex, &sched->lock) {
		ret = sched_stop_group_sync(group, false);
		KUNIT_ASSERT_EQ(test, ret, 0);
		KUNIT_ASSERT_EQ(test, group->state, PANTHOR_CS_GROUP_SUSPENDED);
	}

	/* Disable FW */
	panthor_kunit_helper_remove_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID));

	/* YIELD_NOW -> Close Window */
	panthor_kunit_helper_reg_set(test, WINDOW_STATUS, 0);
	window_status = panthor_kunit_helper_reg_get(test, WINDOW_STATUS)
			& WINDOW_STATUS_WINDOW_OPEN;
	KUNIT_ASSERT_EQ(test, window_status, 0);

	/* Call suspend as a result of WINDOW_CLOSED interrupt from YIELD_NOW */
	ret = panthor_sched_suspend(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_TRUE(test, sched->suspended);

	/* Restore FW */
	panthor_kunit_helper_set_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 0,
						   glb_doorbell_on_write);

	/* Open Window */
	panthor_kunit_helper_window_status_open_set(test);
	window_status = (panthor_kunit_helper_reg_get(test, WINDOW_STATUS)
			& WINDOW_STATUS_WINDOW_OPEN);
	KUNIT_ASSERT_EQ(test, window_status, WINDOW_STATUS_WINDOW_OPEN);

	/* Resume */
	panthor_sched_resume(ptdev);
	KUNIT_ASSERT_EQ(test, group->idle_queues, 1);
	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_TRUE(test, !sched->suspended);
}

/* Make FW unresponsive, issue START CSG so it stays pending, trigger a suspend, re-enable FW,
 * resume scheduler, and expect the START to be processed
 */
static void panthor_sched_am_test_group_pending_start_suspend_resume_fw_recovery(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	int ret = 0;

	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);
	kunit_activate_static_stub(test, panthor_fw_gpu_suspend,
				   sched_am_test_panthor_fw_gpu_suspend);

	/* Remove on_write callback to simulate FW unresponsiveness */
	panthor_kunit_helper_remove_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID));
	/* Add on_write callback to enqueue write requests*/
	panthor_kunit_helper_set_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 0,
						   glb_doorbell_on_write_enqueue_reqs);

	scoped_guard(mutex, &sched->lock) {
		/* move it to the runnable list */
		list_move_tail(&group->run_node, &sched->groups.runnable[group->priority]);
		sched->groups.nr_runnable++;

		ret = panthor_start_group(group);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_NE(test, group->state, PANTHOR_CS_GROUP_ACTIVE);

	/* Suspend */
	ret = panthor_sched_suspend(ptdev);
	/* Expect -EBUSY as START request is pending*/
	KUNIT_ASSERT_EQ(test, ret, -EBUSY);

	/* Dequeue all pending write request and restore original on_write callback */
	dequeue_write_reqs(test);
	panthor_kunit_helper_set_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 0,
						   glb_doorbell_on_write);

	/* Resume */
	panthor_sched_resume(ptdev);

	/* Check if group was started and is active after resume */
	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_ACTIVE),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
}

/* Activate CSG, make FW unresponsive, issue TERMINATE CSG so it stays pending, trigger a suspend,
 * re-enable FW, resume scheduler, and expect TERMINATE to be processed
 */
static void panthor_sched_am_test_group_pending_term_suspend_resume_fw_recovery(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct sched_am_test_data *priv = (typeof(priv))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_scheduler *sched = ptdev->scheduler;
	struct panthor_group *group = priv->group;
	int ret = 0;

	kunit_activate_static_stub(test, panthor_pm_mark_no_resume_start,
				   test_panthor_pm_mark_no_resume_start);
	kunit_activate_static_stub(test, panthor_fw_gpu_suspend,
				   sched_am_test_panthor_fw_gpu_suspend);

	scoped_guard(mutex, &sched->lock) {
		/* move it to the runnable list */
		list_move_tail(&group->run_node, &sched->groups.runnable[group->priority]);
		sched->groups.nr_runnable++;

		ret = panthor_start_group(group);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	/* Ensure the group was started */
	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_ACTIVE),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);

	/* Remove on_write callback to simulate FW unresponsiveness */
	panthor_kunit_helper_remove_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID));
	/* Add on_write callback to enqueue write requests*/
	panthor_kunit_helper_set_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 0,
						   glb_doorbell_on_write_enqueue_reqs);

	/* Destroy group */
	ret = panthor_group_destroy(priv->pfile, priv->group->handle);
	KUNIT_ASSERT_EQ(test, ret, 0);
	scoped_guard(mutex, &sched->lock)
		KUNIT_ASSERT_NE(test, group->state, PANTHOR_CS_GROUP_TERMINATED);

	/* Suspend */
	ret = panthor_sched_suspend(ptdev);
	/* Expect -EBUSY as TERMINATE request is pending*/
	KUNIT_ASSERT_EQ(test, ret, -EBUSY);

	/* Dequeue all pending write request and restore original on_write callback */
	dequeue_write_reqs(test);
	panthor_kunit_helper_set_gpu_write_handler(test, CSF_DOORBELL(CSF_GLB_DOORBELL_ID), 0,
						   glb_doorbell_on_write);

	/* Resume */
	panthor_sched_resume(ptdev);

	/* Check if group was terminated after resume */
	ret = wait_event_timeout(sched->sched_waitqueue,
				 check_group_state_eq(test, group, PANTHOR_CS_GROUP_TERMINATED),
				 msecs_to_jiffies(CSG_START_TIMEOUT_MS));
	KUNIT_ASSERT_TRUE(test, ret > 0);
}

static void panthor_sched_am_test_group_handles_unique_across_files(struct kunit *test)
{
	struct panthor_kunit_context *ctx = test->priv;
	struct sched_am_test_data *priv = ctx->priv;
	struct panthor_group *other_group;
	struct panthor_file *other_pfile;
	int other_vm_id;

	other_pfile = panthor_kunit_helper_alloc_pfile(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other_pfile);

	other_vm_id = panthor_kunit_helper_create_vm_id(test, other_pfile);
	KUNIT_ASSERT_GE(test, other_vm_id, 0);

	other_group = panthor_mock_sched_am_group_create(test, other_pfile,
							 other_vm_id, TEST_NR_QUEUES);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, other_group);

	/* gids are pool-local, so they can match across files. Handles must not. */
	KUNIT_ASSERT_EQ(test, priv->group->gid, 1u);
	KUNIT_ASSERT_EQ(test, other_group->gid, 1u);
	KUNIT_ASSERT_NE(test, priv->group->handle, other_group->handle);
}

static struct kunit_case sched_am_tests[] = {
	KUNIT_CASE(panthor_sched_am_test_group_lifecycle_suspend_resume_hl),
	KUNIT_CASE(panthor_sched_am_test_group_lifecycle_suspend_resume_ll),
	KUNIT_CASE(panthor_sched_am_test_group_start_destroy_immediate),
	KUNIT_CASE(panthor_sched_am_test_group_start_suspend_immediate),
	KUNIT_CASE(panthor_sched_am_test_group_start_fw_stopped),
	KUNIT_CASE(panthor_sched_am_test_group_start_yield_now),
	KUNIT_CASE(panthor_sched_am_test_group_stop_yield_now),
	KUNIT_CASE(panthor_sched_am_test_group_pending_start_suspend_resume_fw_recovery),
	KUNIT_CASE(panthor_sched_am_test_group_pending_term_suspend_resume_fw_recovery),
	KUNIT_CASE(panthor_sched_am_test_group_handles_unique_across_files),
	{ /* SENTINEL */ },
};

static struct kunit_suite sched_am_test_suite = {
	.name = "panthor_sched_am_test",
	.test_cases = sched_am_tests,
	.init = sched_am_test_init,
};

kunit_test_suite(sched_am_test_suite);
