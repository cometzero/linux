// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

/*
 * Part of the Mali reference arbiter
 */

#include <linux/hrtimer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "panthor_arbiter.h"
#include "panthor_arbiter_gpu_subinstance.h"
#include "panthor_arbiter_internal.h"
#include "panthor_arbiter_sysfs.h"

/* Maximum access window mask */
#define MAX_AW_MASK 0xFFFF

/**
 * struct registered_vm - Stores a pointer to a registered VM
 * @entry:    List entry for reg_vms_list.
 * @vm:       private Arbiter VM data used to identify and work with each VM.
 *
 * Keep track of each VM registered with the arbiter.
 */
struct registered_vm {
	struct list_head entry;
	struct panthor_arb_priv_data *vm;
};

/**
 * struct slice - Arbiter representation of a slice
 * @index: Index of the slice
 * @arb: Arbiter handle
 */
struct slice {
	int index;
	struct panthor_arb *arb;
};

/**
 * struct gpu_subinstance_info - contain information around gpu-subinstances
 * @gsi_enabled: true when the gpu-subinstance is initialized.
 * @gpu_subinstance: gpu-subinstance representations
 * @gsi_mutex: Mutex to protect gpu-subinstance state
 * @gsi_access_windows: An access window mask assigned to gpu-subinstance.
 *                      Set via sysfs.
 * @gsi_slices: A slice mask assigned to gpu-subinstance.
 *              Set via sysfs when configurable.
 * @repart_if: Re-partition interfaces to change slices on gpu-subinstances
 *             This will be NULL when repartition is not supported.
 */
struct gpu_subinstance_info {
	bool gsi_enabled;
	struct panthor_arb_gpu_subinstance *gpu_subinstance;
	struct mutex gsi_mutex;
	u32 gsi_access_windows;
	u32 gsi_slices;
	struct repartition_interface repart_if;
};

/**
 * struct panthor_arb - Internal Arbiter state information
 * @arb_data: Embedded public arbiter device data.
 * @dev: Device for arbiter (only single Arbiter device supported).
 * @sysfs: SysFS data
 * @gsi_lock: Global gpu-subinstance lock to protect cross-GSI
 *            state when assigning slices and AWs
 * @gsi_info: gpu-subinstance information structure.
 * @slices: Slices representations
 * @pwr_priv: Arbiter power sub-module private data
 * @vm_list_lock: Lock to protect Arbiter VM state across wait_list and
 *                reg_vms_list
 * @wait_list: Global GPU request list for all VMs that are currently
 *             not assigned to any gpu-subinstances.
 * @reg_vms_list: List of VMs registered with the Arbiter
 * @rg_ops: Resource group operations,
 *          available when hardware separation is supported.
 */
struct panthor_arb {
	struct panthor_arb_data arb_data;
	struct device *dev;
	struct panthor_arb_sysfs *sysfs;

	/* global gpu-subinstance lock */
	struct mutex gsi_lock;

	/* gpu-subinstance information */
	struct gpu_subinstance_info gsi_info[PANTHOR_AM_PARTITION_COUNT];

	/* slice information */
	struct slice *slices[PANTHOR_AM_SLICES_COUNT];

	/* power information */
	void *pwr_priv;

	/* VM lists lock */
	struct mutex vm_list_lock;

	/* vm information */
	struct list_head wait_list;
	struct list_head reg_vms_list;
	struct resource_group_ops *rg_ops;
};

/**
 * arb_from_data() - Convert arb_data to arb
 * @arb_data: The arbiter device
 *
 * Return: arb data or NULL if input parameter was NULL
 */
static inline struct panthor_arb *arb_from_data(struct panthor_arb_data *arb_data)
{
	if (likely(arb_data))
		return container_of(arb_data, struct panthor_arb, arb_data);
	return NULL;
}

/**
 * get_slice_assignment() - Get the slice assignment for a gpu-subinstance
 * @arb: Arbiter data
 * @gsi_idx: gpu-subinstance index
 * @buf: Pointer to a u32 for the resulting assignment mask
 *
 * gsi_lock is not required here as the slice assignment is protected
 * by gsi_mutex
 *
 * Return: 0 on success, or error code
 */
static int get_slice_assignment(struct panthor_arb *arb, u8 gsi_idx, u32 *buf)
{
	if (!arb || !buf || gsi_idx >= PANTHOR_AM_PARTITION_COUNT)
		return -EINVAL;

	if (arb->gsi_info[gsi_idx].gsi_enabled) {
		mutex_lock(&arb->gsi_info[gsi_idx].gsi_mutex);
		*buf = arb->gsi_info[gsi_idx].gsi_slices;
		mutex_unlock(&arb->gsi_info[gsi_idx].gsi_mutex);
	}

	return 0;
}

/**
 * set_slice_assignment() - Set the slice assignment for a gpu-subinstance
 * @arb: Arbiter data
 * @gsi_idx: gpu-subinstance index
 * @new_slices: Assigned slice mask
 * @old_slices: Previous slice mask
 *
 * gsi_lock is required here as the slice assignment must be synchronized,
 * otherwise different gpu-subinstances can race assigning the same slices
 * via SysFS
 *
 * Return:
 * * 0		- success.
 * * -EINVAL	- invalid argument.
 * * -ENODEV	- expected interface not available.
 * * -EIO	- failed with hardware fault.
 */
static int set_slice_assignment(struct panthor_arb *arb, u8 gsi_idx, u32 new_slices,
				u32 *old_slices)
{
	struct panthor_arb_gpu_subinstance *gsi_ptr;
	u32 slice_mask = 0;
	int ret = 0;
	u32 i;

	if (!arb || !arb->dev || !old_slices) {
		pr_err("%s : Invalid argument.\n", __func__);
		return -EINVAL;
	}

	if (gsi_idx >= PANTHOR_AM_PARTITION_COUNT) {
		dev_err(arb->dev, "gpu-subinstance index out of range.\n");
		return -EINVAL;
	}

	/* Basic check that the mask only contains bits for the whole GPU */
	if (new_slices >= (1 << PANTHOR_AM_SLICES_COUNT)) {
		dev_err(arb->dev, "Slice mask out of range.\n");
		return -EINVAL;
	}

	if (!arb->gsi_info[gsi_idx].gsi_enabled) {
		dev_err(arb->dev, "No gpu-subinstance built for the interface ID %d\n", gsi_idx);
		return -EINVAL;
	}

	if (!arb->rg_ops || !arb->rg_ops->get_slice_mask) {
		dev_err(arb->dev, "NULL function pointers for Resource Group.\n");
		return -EINVAL;
	}

	/* Take the gsi_lock to avoid gpu-subinstances racing slice assignment */
	guard(mutex)(&arb->gsi_lock);

	/* Get the lock for the GSI being assigned slices */
	mutex_lock(&arb->gsi_info[gsi_idx].gsi_mutex);
	gsi_ptr = arb->gsi_info[gsi_idx].gpu_subinstance;
	*old_slices = arb->gsi_info[gsi_idx].gsi_slices;

	if (*old_slices == new_slices)
		goto exit;

	ret = arb->rg_ops->get_slice_mask(arb->dev, &slice_mask);
	if (ret) {
		dev_err(arb->dev, "Get Slice Mask failed.\n");
		ret = -EIO;
		goto exit;
	}

	/* Check that the requested slice is in this RG */
	if (new_slices & ~slice_mask) {
		dev_err(arb->dev, "Slice not in resource group.\n");
		ret = -EINVAL;
		goto exit;
	}

	/* Check that the requested slice is not sparse */
	if (new_slices & (new_slices + (new_slices & (0u - new_slices)))) {
		dev_err(arb->dev, "Slice mask is sparse.\n");
		ret = -EINVAL;
		goto exit;
	}

	/* Check that the requested slice is not in another gpu-subinstance */
	for (i = 0; i < PANTHOR_AM_PARTITION_COUNT; i++) {
		/* This comparison is safe because we hold the global GSI lock */
		if (i != gsi_idx && arb->gsi_info[i].gsi_enabled &&
		    (arb->gsi_info[i].gsi_slices & new_slices)) {
			dev_err(arb->dev,
				"Slice in another gpu-subinstance.\n");
			ret = -EINVAL;
			goto exit;
		}
	}

	/* Stop gpu-subinstance */
	panthor_arbiter_gsi_stop(gsi_ptr);

	/* Assign slices to partition with repart_if operations */
	if (!arb->gsi_info[gsi_idx].repart_if.ops ||
	    !arb->gsi_info[gsi_idx].repart_if.ops->assign_slices) {
		dev_err(arb->dev, "P%u: Re-partition interface not available.\n", gsi_idx);
		ret = -ENODEV;
		goto gsi_start_exit;
	}
	ret = arb->gsi_info[gsi_idx].repart_if.ops->assign_slices(
		arb->gsi_info[gsi_idx].repart_if.dev, new_slices);
	if (ret) {
		dev_err(arb->dev, "Failed to assign slices.\n");
		ret = -EIO;
		goto gsi_start_exit;
	}

	/* Update gsi_info accordingly */
	arb->gsi_info[gsi_idx].gsi_slices = new_slices;
	if (new_slices) {
		/* Set GSI_FLAG_SLICE_ASSIGNED flag */
		panthor_arbiter_gsi_flag_set(arb->gsi_info[gsi_idx].gpu_subinstance,
					     GSI_FLAG_SLICE_ASSIGNED);
	} else {
		/* Clear GSI_FLAG_SLICE_ASSIGNED flag */
		panthor_arbiter_gsi_flag_clear(arb->gsi_info[gsi_idx].gpu_subinstance,
					       GSI_FLAG_SLICE_ASSIGNED);
	}

gsi_start_exit:
	/* Start gpu-subinstance */
	panthor_arbiter_gsi_start(gsi_ptr);

exit:
	/* Release lock */
	mutex_unlock(&arb->gsi_info[gsi_idx].gsi_mutex);

	return ret;
}

/**
 * get_aw_assignment() - Get the per-subinstance AW assignment
 * @arb: Arbiter data
 * @gsi_idx: gpu-subinstance index
 * @buf: Pointer to a u32 for the resulting assignment mask
 *
 * gsi_lock is not required here as the AW assignment is protected
 * by gsi_mutex
 *
 * Return: 0 on success, or error code
 */
static int get_aw_assignment(struct panthor_arb *arb, u8 gsi_idx, u32 *buf)
{
	if (!arb || !buf || gsi_idx >= PANTHOR_AM_PARTITION_COUNT)
		return -EINVAL;

	if (arb->gsi_info[gsi_idx].gsi_enabled) {
		mutex_lock(&arb->gsi_info[gsi_idx].gsi_mutex);
		*buf = arb->gsi_info[gsi_idx].gsi_access_windows;
		mutex_unlock(&arb->gsi_info[gsi_idx].gsi_mutex);
	}

	return 0;
}

/**
 * set_aw_assignment() - Set the AW assignment for a gpu-subinstance
 * @arb: Arbiter data
 * @gsi_idx: gpu-subinstance index
 * @new_access_windows: Assigned AW mask
 * @old_access_windows: Previously assigned AW mask
 *
 * gsi_lock is required here as the AW assignment must be synchronized,
 * otherwise different gpu-subinstances can race assigning the same AWs
 * via SysFS
 *
 * Return:
 * * 0		- success.
 * * -EINVAL	- invalid argument.
 * * -EIO	- failed with hardware fault.
 * * -EFAULT	- failed with software fault.
 */
static int set_aw_assignment(struct panthor_arb *arb, u8 gsi_idx, u32 new_access_windows,
			     u32 *old_access_windows)
{
	struct panthor_arb_gpu_subinstance *gsi_ptr;
	u32 current_aws = 0, aw_mask = 0;
	u32 i, j;
	struct panthor_arb_priv_data *cur_vm, *tmp_vm;

	if (!arb || !arb->dev || !old_access_windows) {
		pr_err("%s : Invalid argument.\n", __func__);
		return -EINVAL;
	}

	if (new_access_windows > MAX_AW_MASK) {
		dev_err(arb->dev, "Invalid AW mask = %d\n", new_access_windows);
		return -EINVAL;
	}

	if (gsi_idx >= PANTHOR_AM_PARTITION_COUNT) {
		dev_err(arb->dev, "gpu-subinstance index out of range.\n");
		return -EINVAL;
	}

	if (!arb->gsi_info[gsi_idx].gsi_enabled) {
		dev_err(arb->dev, "No gpu-subinstance built for the interface ID %d\n", gsi_idx);
		return -EINVAL;
	}

	if (!arb->rg_ops || !arb->rg_ops->get_aw_mask) {
		dev_err(arb->dev, "NULL function pointers for Resource Group.\n");
		return -EINVAL;
	}

	/* Take the gsi_lock to avoid gpu-subinstances racing AW assignment */
	guard(mutex)(&arb->gsi_lock);

	/* Get the lock for the GSI being assigned AWs */
	guard(mutex)(&arb->gsi_info[gsi_idx].gsi_mutex);

	gsi_ptr = arb->gsi_info[gsi_idx].gpu_subinstance;
	current_aws = arb->gsi_info[gsi_idx].gsi_access_windows;
	*old_access_windows = current_aws;

	if (current_aws == new_access_windows)
		return 0;

	if (arb->rg_ops->get_aw_mask(arb->dev, &aw_mask)) {
		dev_err(arb->dev, "Get Access Window Mask failed.\n");
		return -EIO;
	}

	/* Check the request is allowed */
	for (i = 0; i < PANTHOR_AM_ACCESS_WINDOW_COUNT; i++) {
		u32 cur_aw_bit = 1 << i;

		if (!(new_access_windows & cur_aw_bit))
			continue;

		/* Check that the requested AW is in this RG */
		if (!(aw_mask & cur_aw_bit)) {
			dev_err(arb->dev, "AW%u not in RG\n", i);
			return -EINVAL;
		}

		/* Check that the requested AW is not in another gpu-subinstance */
		for (j = 0; j < PANTHOR_AM_PARTITION_COUNT; j++) {
			if (!arb->gsi_info[j].gsi_enabled)
				continue;

			/* This comparison is safe because we hold the global GSI lock */
			if (j != gsi_idx && (arb->gsi_info[j].gsi_access_windows & cur_aw_bit)) {
				dev_err(arb->dev, "AW%u already assigned to P%u\n", i, j);
				return -EINVAL;
			}
		}
	}

	/* Stop gpu-subinstance */
	panthor_arbiter_gsi_stop(gsi_ptr);

	/* Update gsi_access_window */
	arb->gsi_info[gsi_idx].gsi_access_windows = new_access_windows;

	/* Get VM state lock */
	guard(mutex)(&arb->vm_list_lock);

	/* Check arbiter wait list with new AW_MASK and add them to new gpu-subinstance */
	list_for_each_entry_safe(cur_vm, tmp_vm, &arb->wait_list, entry) {
		if ((1 << cur_vm->info.id) & new_access_windows) {
			/* Remove the VM from Arbiter wait-queue */
			list_del_init(&cur_vm->entry);

			/* Add the VM to new gpu-subinstance */
			panthor_arbiter_gsi_gpu_request(cur_vm, gsi_ptr);
		}
	}

	/* Move requested VMs in AWs being unassigned into the arbiter wait_list */
	for (i = 0; i < PANTHOR_AM_ACCESS_WINDOW_COUNT; i++) {
		u32 cur_aw_bit = 1 << i;

		if ((*old_access_windows & cur_aw_bit) && !(new_access_windows & cur_aw_bit)) {
			struct registered_vm *reg_vm;

			list_for_each_entry(reg_vm, &arb->reg_vms_list, entry) {
				if (reg_vm->vm->info.id == i) {
					bool requested;

					/* Remove the VM from the gpu-subinstance */
					requested =
						panthor_arbiter_gsi_remove_vm(gsi_ptr, reg_vm->vm);

					/* Add the VM to the wait-list if it was in req-list */
					if (requested)
						list_add_tail(&reg_vm->vm->entry, &arb->wait_list);

					break;
				}
			}
		}
	}

	/* Start gpu-subinstance */
	panthor_arbiter_gsi_start(gsi_ptr);

	return 0;
}

/**
 * reg_assign_if() - Register VM assign interface
 * @arb_data:  Arbiter public data exposed (see panthor_arb_data).
 * @vm_assign: GPU to VM assign interfaces.
 *
 * Register a VM assign interface to be used by the Arbiter to assign a gpu-
 * subinstance to a specific VM. If hardware separation is not supported, just the
 * interface index zero (see vm_assign_interface) should be registered.
 *
 * Return:
 * * 0		- successful.
 * * -EINVAL	- invalid argument.
 * * -EFAULT	- failed with software fault.
 */
static int reg_assign_if(struct panthor_arb_data *arb_data, struct vm_assign_interface vm_assign)
{
	struct panthor_arb *arb;
	int ret = 0;

	if (WARN_ON(!arb_data || !vm_assign.ops)) {
		pr_err("%s: Invalid argument.\n", __func__);
		return -EINVAL;
	}

	if (unlikely(!vm_assign.ops->assign_vm || !vm_assign.ops->unassign_vm)) {
		pr_err("%s: Missing VM assign interface callbacks\n", __func__);
		return -EINVAL;
	}

	arb = arb_from_data(arb_data);
	if (!arb) {
		pr_err("%s: Arbiter not initialized or arb_data invalid\n", __func__);
		return -EINVAL;
	}

	/* register VM Assign interface */
	mutex_lock(&arb->gsi_info[vm_assign.if_id].gsi_mutex);

	if (arb->gsi_info[vm_assign.if_id].gsi_enabled) {
		ret = panthor_arbiter_gsi_register_assign_if(
			arb->gsi_info[vm_assign.if_id].gpu_subinstance, vm_assign);
	} else {
		dev_err(arb->dev, "No gpu-subinstance built for the interface ID %d\n",
			vm_assign.if_id);
		ret = -EINVAL;
	}

	mutex_unlock(&arb->gsi_info[vm_assign.if_id].gsi_mutex);

	return ret;
}

/**
 * unreg_assign_if() - Unregister VM assign interface
 * @arb_data: Arbiter public data exposed (see panthor_arb_data).
 * @if_id:    Index of the interface to be unregistered. Should be zero in case
 *            hardware separation is not supported.
 *
 * Unregister the VM assign interface of index if_id from the Arbiter. If
 * hardware separation is not supported, just the interface index zero (see
 * vm_assign_interface) should have been registered (see arb_reg_assign_if).
 */
static void unreg_assign_if(struct panthor_arb_data *arb_data, u32 if_id)
{
	struct panthor_arb *arb;

	if (WARN_ON(!arb_data || if_id >= PANTHOR_AM_PARTITION_COUNT)) {
		pr_err("%s: Invalid argument.\n", __func__);
		return;
	}

	arb = arb_from_data(arb_data);
	if (!arb) {
		pr_err("%s: Arbiter not initialized or arb_data invalid\n", __func__);
		return;
	}

	/* unregister VM Assign interface */
	mutex_lock(&arb->gsi_info[if_id].gsi_mutex);

	if (arb->gsi_info[if_id].gsi_enabled)
		panthor_arbiter_gsi_unregister_assign_if(arb->gsi_info[if_id].gpu_subinstance);
	else
		dev_err(arb->dev, "No gpu-subinstance built for the interface %d\n", if_id);

	mutex_unlock(&arb->gsi_info[if_id].gsi_mutex);
}

/**
 * locked_instance_from_vm_id() - Returns the assigned gpu-subinstance from the
 *                                 given VM id.
 * @arb: Arbiter data
 * @vm_id: VM index
 *
 * Be aware that if found, the gpu-subinstance will be returned locked so the
 * assigned AWs cannot change.
 *
 * Return: Locked owning gpu-subinstance index, or -1 if no gpu-subinstance is found
 */
static int locked_instance_from_vm_id(struct panthor_arb *arb, u32 vm_id)
{
	int i;

	for (i = 0; i < PANTHOR_AM_PARTITION_COUNT; i++) {
		if (!arb->gsi_info[i].gsi_enabled)
			continue;

		mutex_lock(&arb->gsi_info[i].gsi_mutex);

		if (arb->gsi_info[i].gsi_access_windows & (1 << vm_id))
			return i;

		mutex_unlock(&arb->gsi_info[i].gsi_mutex);
	}

	return -1;
}

/**
 * gpu_stopped() - VM KBase driver is in stopped state GPU is not being used
 * @arb_vm: Opaque pointer to the Arbiter VM data populated by the arbiter
 *          during the registration.
 * @req_again: VM has work pending and still wants the GPU
 *
 * VM must no longer use the GPU once this function has been called until
 * gpu_granted has been called by the Arbiter.
 */
static void gpu_stopped(struct panthor_arb_priv_data *arb_vm, bool req_again)
{
	struct panthor_arb *arb;
	struct panthor_arb_priv_data *cur_vm;
	int gsi_idx;

	if (WARN_ON(!arb_vm) || WARN_ON(!arb_vm->arb))
		return;
	arb = arb_vm->arb;

	/* Get gpu-subinstance index with lock */
	gsi_idx = locked_instance_from_vm_id(arb, arb_vm->info.id);

	/*
	 * We may have received this stopped after an arbiter restart
	 * and before a gpu-subinstance has been re-assigned to vm.
	 * In such case, use wait-list of arbiter, not req-list of the gpu-subinstance.
	 */
	if (gsi_idx < 0) {
		if (req_again) {
			scoped_guard(mutex, &arb->vm_list_lock)
			{
				list_for_each_entry(cur_vm, &arb->wait_list, entry) {
					if (cur_vm == arb_vm)
						return;
				}
				dev_dbg(arb->dev,
					"Adding VM %u to partitionless wait list (after a restart)\n",
					arb_vm->info.id);
				list_add_tail(&arb_vm->entry, &arb->wait_list);
			}
		} else {
			dev_warn(arb->dev,
				 "GPU_STOPPED from VM %u not assigned to a gpu-subinstance\n",
				 arb_vm->info.id);
		}
		return;
	}

	dev_dbg(arb->dev, "P%u: %u, req_again: %d\n", gsi_idx, arb_vm->info.id, req_again);

	/* Call a handler function on gpu-subinstance */
	panthor_arbiter_gsi_gpu_stopped(arb_vm, arb->gsi_info[gsi_idx].gpu_subinstance, req_again);

	/* Unlock gpu-subinstance mutex */
	mutex_unlock(&arb->gsi_info[gsi_idx].gsi_mutex);
}

/**
 * gpu_request() - Request GPU time
 * @arb_vm: Opaque pointer to the Arbiter VM data populated by the arbiter
 *          during the registration.
 *
 * Called by a VM comms device to request GPU time. The Arbiter should respond
 * when ready with a callback to gpu_granted.
 */
static void gpu_request(struct panthor_arb_priv_data *arb_vm)
{
	struct panthor_arb *arb;
	struct panthor_arb_priv_data *cur_vm;
	int gsi_idx;

	if (WARN_ON(!arb_vm) || WARN_ON(!arb_vm->arb))
		return;
	arb = arb_vm->arb;

	/* Get gpu-subinstance index with lock */
	gsi_idx = locked_instance_from_vm_id(arb, arb_vm->info.id);

	/* VM is not assigned to any gpu-subinstance. Add it to arbiter wait-list. */
	if (gsi_idx < 0) {
		scoped_guard(mutex, &arb->vm_list_lock)
		{
			list_for_each_entry(cur_vm, &arb->wait_list, entry) {
				if (cur_vm == arb_vm)
					return;
			}
			list_add_tail(&arb_vm->entry, &arb->wait_list);
		}
		dev_warn(arb->dev, "GPU_REQUEST from VM %u not assigned to a gpu-subinstance.\n",
			 arb_vm->info.id);
		return;
	}

	/* Call a handler function on gpu-subinstance */
	panthor_arbiter_gsi_gpu_request(arb_vm, arb->gsi_info[gsi_idx].gpu_subinstance);

	/* Unlock gpu-subinstance mutex */
	mutex_unlock(&arb->gsi_info[gsi_idx].gsi_mutex);
}

/**
 * register_vm() - Register a VM comms device
 * @arb_data: Arbiter public data exposed (see panthor_arb_data).
 * @vm_info: The VM info data populated by caller (see panthor_vm_data).
 * @vm: Opaque pointer to the private VM data used by the backend to identify
 *      the VMs. The Arbiter must pass this pointer back in the VM callbacks
 *      every time it needs to communicate to this VM being registered by this
 *      function.
 * @arb_vm: Opaque pointer to the private Arbiter VM data used by the Arbiter to
 *          identify and work with each VM. This is populated by the Arbiter in
 *          this function. The backend must pass this pointer back in the
 *          Arbiter callbacks every time this VM being registered needs to
 *          communicate with the Arbiter.
 *
 * This function must be called first before a VM comms device instance can use
 * the arbiter functionality.
 *
 * Return:
 * * 0		- successful.
 * * -EINVAL	- invalid argument.
 * * -ENOMEM	- out of memory.
 */
static int register_vm(struct panthor_arb_data *arb_data, struct panthor_vm_data *vm_info,
		       struct panthor_vm_priv_data *vm, struct panthor_arb_priv_data **arb_vm)
{
	struct panthor_arb *arb;
	struct panthor_arb_priv_data *priv_vm;
	struct registered_vm *reg_vm;
	int i;

	if (WARN_ON(!arb_data || !vm_info || !vm || !arb_vm)) {
		if (arb_vm)
			*arb_vm = NULL;
		pr_err("%s : Invalid argument.\n", __func__);
		return -EINVAL;
	}

	if (unlikely(!vm_info->dev || !vm_info->ops.gpu_stop || !vm_info->ops.gpu_lost)) {
		pr_err("%s : VM ops functions are invalid.\n", __func__);
		return -EINVAL;
	}

	arb = arb_from_data(arb_data);

	scoped_guard(mutex, &arb->vm_list_lock)
	{
		list_for_each_entry(reg_vm, &arb->reg_vms_list, entry) {
			if (reg_vm->vm->info.id == vm_info->id) {
				dev_warn(arb->dev, "VM %u already registered.\n", vm_info->id);
				*arb_vm = reg_vm->vm;
				return 0;
			}
		}

		dev_dbg(arb->dev, "Registering VM %u\n", vm_info->id);

		priv_vm = devm_kzalloc(arb->dev, sizeof(struct panthor_arb_priv_data), GFP_KERNEL);
		if (!priv_vm)
			return -ENOMEM;

		priv_vm->info = *vm_info;
		priv_vm->arb = arb;
		priv_vm->gpu_lost = false;
		priv_vm->vm = vm;
		INIT_LIST_HEAD(&priv_vm->entry);

		reg_vm = devm_kzalloc(arb->dev, sizeof(struct registered_vm), GFP_KERNEL);
		if (!reg_vm)
			return -ENOMEM;

		reg_vm->vm = priv_vm;
		INIT_LIST_HEAD(&reg_vm->entry);
		list_add_tail(&reg_vm->entry, &arb->reg_vms_list);
	}

	*arb_vm = priv_vm;

	/*
	 * Call remove_vm function for all gpu-subinstances.
	 * This is for arbiter restart case to synchronize active VMs.
	 */
	for (i = 0; i < PANTHOR_AM_PARTITION_COUNT; i++) {
		bool requested;

		if (!arb->gsi_info[i].gsi_enabled)
			continue;

		mutex_lock(&arb->gsi_info[i].gsi_mutex);
		requested =
			panthor_arbiter_gsi_remove_vm(arb->gsi_info[i].gpu_subinstance, priv_vm);
		mutex_unlock(&arb->gsi_info[i].gsi_mutex);

		if (unlikely(requested))
			dev_err(arb->dev, "VM-%u is in req_list of GSI-%d.\n", vm_info->id, i);
	}

	return 0;
}

/**
 * unregister_vm() - Unregister a VM comms device
 * @arb_vm: Opaque pointer to the Arbiter VM data populated by the arbiter
 * during the registration.
 *
 * This function must be called before the VM comms device is unloaded to sever
 * the connection.
 */
static void unregister_vm(struct panthor_arb_priv_data *arb_vm)
{
	struct panthor_arb *arb;
	u32 arb_vm_id;
	int gsi_idx;
	struct registered_vm *reg_vm, *reg_tmp_vm;
	bool requested;

	if (WARN_ON(!arb_vm) || WARN_ON(!arb_vm->arb))
		return;
	arb = arb_vm->arb;
	arb_vm_id = arb_vm->info.id;

	/* Get gpu-subinstance index with lock */
	gsi_idx = locked_instance_from_vm_id(arb, arb_vm_id);

	/* Remove VM from gpu-subinstance, if assigned */
	if (gsi_idx >= 0) {
		requested = panthor_arbiter_gsi_remove_vm(
			arb->gsi_info[gsi_idx].gpu_subinstance, arb_vm);
		if (requested)
			dev_warn(
				arb->dev,
				"VM %u requested GPU when it's unregistered.\n",
				arb_vm_id);

		mutex_unlock(&arb->gsi_info[gsi_idx].gsi_mutex);
	}

	/* Release resources for VM structures */
	scoped_guard(mutex, &arb->vm_list_lock)
	{
		list_for_each_entry_safe(reg_vm, reg_tmp_vm, &arb->reg_vms_list,
					 entry) {
			if (reg_vm->vm->info.id == arb_vm_id) {
				list_del(&reg_vm->entry);
				devm_kfree(arb->dev, reg_vm);
				break;
			}
		}
	}
	devm_kfree(arb->dev, arb_vm);

	dev_dbg(arb->dev, "%s %u\n", __func__, arb_vm_id);
}

static void handle_gsi_cb_lock(struct panthor_arb *arb, u32 gsi_idx)
{
	if (unlikely(!arb || gsi_idx >= PANTHOR_AM_PARTITION_COUNT)) {
		pr_err("%s: Invalid parameter! (arb = %pK, gsi_idx = %d\n)", __func__, arb,
		       gsi_idx);
		return;
	}

	if (arb->gsi_info[gsi_idx].gsi_enabled)
		mutex_lock(&arb->gsi_info[gsi_idx].gsi_mutex);
}

static void handle_gsi_cb_lock_assert_held(struct panthor_arb *arb, u32 gsi_idx)
{
	if (unlikely(!arb || gsi_idx >= PANTHOR_AM_PARTITION_COUNT)) {
		pr_err("%s: Invalid parameter! (arb = %pK, gsi_idx = %d\n)", __func__, arb,
		       gsi_idx);
		return;
	}

	if (arb->gsi_info[gsi_idx].gsi_enabled)
		lockdep_assert_held(&arb->gsi_info[gsi_idx].gsi_mutex);
}

static void handle_gsi_cb_unlock(struct panthor_arb *arb, u32 gsi_idx)
{
	if (unlikely(!arb || gsi_idx >= PANTHOR_AM_PARTITION_COUNT)) {
		pr_err("%s: Invalid parameter! (arb = %pK, gsi_idx = %d\n)", __func__, arb,
		       gsi_idx);
		return;
	}

	if (arb->gsi_info[gsi_idx].gsi_enabled)
		mutex_unlock(&arb->gsi_info[gsi_idx].gsi_mutex);
}

static void handle_gsi_cb_active(struct panthor_arb *arb, u32 gsi_idx)
{
	if (unlikely(!arb || gsi_idx >= PANTHOR_AM_PARTITION_COUNT)) {
		pr_err("%s: Invalid parameter! (arb = %pK, gsi_idx = %d\n)", __func__, arb,
		       gsi_idx);
		return;
	}
}

static void handle_gsi_cb_idle(struct panthor_arb *arb, u32 gsi_idx)
{
	if (unlikely(!arb || gsi_idx >= PANTHOR_AM_PARTITION_COUNT)) {
		pr_err("%s: Invalid parameter! (arb = %pK, gsi_idx = %d\n)", __func__, arb,
		       gsi_idx);
		return;
	}
}

/**
 * term_slices - Frees allocated slice data structures
 * @arb: Internal Arbiter data
 */
static void term_slices(struct panthor_arb *arb)
{
	u32 i = 0;

	for (i = 0; i < PANTHOR_AM_SLICES_COUNT; i++) {
		kfree(arb->slices[i]);
		arb->slices[i] = NULL;
	}
	panthor_arb_sysfs_free(arb->sysfs);
	arb->sysfs = NULL;
}

/**
 * init_slices - Initialize slice data structures.
 * @arb: Internal Arbiter data
 *
 * Return: 0 on success, otherwise negative linux error code.
 */
static int init_slices(struct panthor_arb *arb)
{
	int err = 0;
	u32 i = 0;
	u32 slice_mask = 0, aw_mask = 0;
	unsigned long mask;

	/* Check if rg_ops has a mandatory functions for repartitioning */
	if (!arb->rg_ops || !arb->rg_ops->get_slice_mask || !arb->rg_ops->get_aw_mask) {
		dev_err(arb->dev, "NULL function pointers in rg_ops\n");
		return -EINVAL;
	}

	/*
	 * Get the Resource Group masks so we can work out the global
	 * indices of the resources
	 */
	err = arb->rg_ops->get_slice_mask(arb->dev, &slice_mask);
	if (err) {
		dev_err(arb->dev, "Cannot get slice-mask\n");
		return -EIO;
	}
	err = arb->rg_ops->get_aw_mask(arb->dev, &aw_mask);
	if (err) {
		dev_err(arb->dev, "Cannot get aw-mask\n");
		return -EIO;
	}

	mask = slice_mask;
	for_each_set_bit(i, &mask, PANTHOR_AM_SLICES_COUNT) {
		arb->slices[i] = kzalloc(sizeof(*arb->slices[i]), GFP_KERNEL);
		if (!arb->slices[i]) {
			err = -ENOMEM;
			goto clean_slices;
		}

		arb->slices[i]->arb = arb;
		arb->slices[i]->index = i;

		/* Create SysFs entry for each slice */
		if (panthor_arb_sysfs_add_slice(arb->sysfs, i, arb->dev)) {
			dev_err(arb->dev, "Failed to create slice %u SysFS entry\n", i);
			err = -EFAULT;
			goto clean_slices;
		}
	}

	return 0;

clean_slices:
	term_slices(arb);

	return err;
}

/**
 * update_arbiter_resources() - Updated the Arbiter internal data based on the
 *                              resources managed by the Arbiter.
 * @arb: Internal Arbiter data
 * @res: Resources interfaces provided by the backend
 *
 * This function takes the resource information and updates the Arbiter internal
 * data. It builds the gpu-subinstances, initialize the slices' information and
 * creates sysfs entries for all resources.
 *
 * Return:
 * * 0		- success.
 * * -EINVAL	- invalid argument.
 * * -ENODEV	- expected interface not available.
 * * -EFAULT	- failed with software fault.
 * * -EIO	- failed with hardware fault.
 * * -ENOMEM	- out of memory.
 */
static int update_arbiter_resources(struct panthor_arb *arb, struct resource_interfaces res)
{
	int err;
	u32 i;
	struct panthor_arb_gsi_cb callbacks = { .cb_lock = handle_gsi_cb_lock,
					     .cb_lock_assert_held = handle_gsi_cb_lock_assert_held,
					     .cb_unlock = handle_gsi_cb_unlock,
					     .cb_active = handle_gsi_cb_active,
					     .cb_idle = handle_gsi_cb_idle };
	u32 num_gsi;

	/* Create the SysFS root */
	arb->sysfs = panthor_arb_sysfs_create_root(arb, arb->dev, get_slice_assignment,
						   set_slice_assignment, get_aw_assignment,
						set_aw_assignment);
	if (!arb->sysfs) {
		dev_err(arb->dev, "Cannot create SysFS root\n");
		err = -EFAULT;
		goto fail;
	}

	/* Initialize slices, when repartition interface is given */
	if (res.repartition) {
		dev_dbg(arb->dev, "Repartition-interface is provided\n");

		err = init_slices(arb);
		if (err)
			goto clean_root;
	}

	/* When resource interfaces are not provided, it is a single GSI. */
	if (res.num_if)
		num_gsi = res.num_if;
	else
		num_gsi = 1;

	/* Initialize Arbiter global GSI lock */
	err = devm_mutex_init(arb->dev, &arb->gsi_lock);
	if (err) {
		dev_err(arb->dev, "Cannot initialize Arbiter GSI mutex\n");
		goto clean_instances;
	}

	/*
	 * Iterate over the resource information, and create gpu-subinstances
	 * that are in the related Resource Group.
	 */
	for (i = 0; i < num_gsi; i++) {
		u32 gsi_id = i;
		bool has_assign_if = (res.vm_assign && res.vm_assign[i]);
		bool has_repart_if = (res.repartition && res.repartition[i]);

		/*
		 * Try to get gsi_id from given resources-interfaces.
		 * When not given, gsi_id will be i.
		 */
		if (has_assign_if) {
			gsi_id = res.vm_assign[i]->if_id;

			/* if-id check */
			if (has_repart_if) {
				if (res.repartition[i]->if_id != gsi_id) {
					dev_err(arb->dev,
						"if-id doesn't match between assign and repart (%u != %u)\n",
						gsi_id, res.repartition[i]->if_id);
					err = -EINVAL;
					goto clean_instances;
				}
			}

			/* assign_vm and unassign_vm are mandatory for vm_assign interface */
			if (unlikely(!res.vm_assign[i]->ops->assign_vm ||
				     !res.vm_assign[i]->ops->unassign_vm)) {
				pr_err("%s: Missing VM assign interface callbacks", __func__);
				err = -EINVAL;
				goto clean_instances;
			}
		} else if (has_repart_if) {
			gsi_id = res.repartition[i]->if_id;
		}

		/* check if given gsi_id is not already in use */
		if (arb->gsi_info[gsi_id].gsi_enabled) {
			dev_err(arb->dev, "P%u: gpu-subinstance is already enabled.\n", gsi_id);
			err = -EFAULT;
			goto clean_instances;
		}

		/* Initialize mutex */
		mutex_init(&arb->gsi_info[gsi_id].gsi_mutex);

		scoped_guard(mutex, &arb->gsi_info[gsi_id].gsi_mutex) {
			/* Make it enabled */
			arb->gsi_info[gsi_id].gsi_enabled = true;

			/* Create gpu-subinstance */
			arb->gsi_info[gsi_id].gpu_subinstance =
				panthor_arbiter_gsi_create(arb->dev, gsi_id, callbacks, arb);
			if (!arb->gsi_info[gsi_id].gpu_subinstance) {
				err = -ENOMEM;
				goto clean_instances;
			}

			if (num_gsi != 1)
				/* Set access-window mask to 0 */
				arb->gsi_info[gsi_id].gsi_access_windows = 0x00;
			else
				/* Set access-window mask to MAX_AW_MASK */
				arb->gsi_info[gsi_id].gsi_access_windows = MAX_AW_MASK;

			dev_info(arb->dev, "P%u: Created gpu-subinstance with aw_mask=0x%x\n",
				 gsi_id, arb->gsi_info[gsi_id].gsi_access_windows);

			/* Register repartition interface if available and initialize slice mask */
			if (has_repart_if) {
				arb->gsi_info[gsi_id].repart_if = *res.repartition[i];

				/* Configure slice to 0x0 */
				arb->gsi_info[gsi_id].gsi_slices = 0x0;
			} else {
				struct repartition_interface dummy_repart_if = {
					0,
				};
				arb->gsi_info[gsi_id].repart_if = dummy_repart_if;

				/* Configure slice to single and set flag */
				arb->gsi_info[gsi_id].gsi_slices = 0x1;
				panthor_arbiter_gsi_flag_set(arb->gsi_info[gsi_id].gpu_subinstance,
							     GSI_FLAG_SLICE_ASSIGNED);
			}

			/* SysFS partition entry setup */
			err = panthor_arb_sysfs_add_partition(arb->sysfs, gsi_id, arb->dev,
							      has_repart_if,
							      arb->gsi_info[gsi_id].gsi_slices);
			if (err) {
				dev_err(arb->dev, "P%u: Cannot create SysFS entry\n", gsi_id);
				err = -EFAULT;
				goto clean_instances;
			}

			/* When it is provided, register assign interface to partition */
			if (has_assign_if) {
				panthor_arbiter_gsi_register_assign_if(
					arb->gsi_info[gsi_id].gpu_subinstance, *res.vm_assign[i]);
			} else {
				/* When not provided, add assign-registration interface to ops */
				arb->arb_data.ops.arb_reg_assign_if = reg_assign_if;
				arb->arb_data.ops.arb_unreg_assign_if = unreg_assign_if;
			}
		}
	}

	/* Initialize Arbiter VM lock */
	err = devm_mutex_init(arb->dev, &arb->vm_list_lock);
	if (err) {
		dev_err(arb->dev, "Cannot initialize Arbiter VM mutex\n");
		goto clean_instances;
	}

	/* Initialize list heads */
	INIT_LIST_HEAD(&arb->wait_list);
	INIT_LIST_HEAD(&arb->reg_vms_list);

	return 0;

clean_instances:
	for (i = 0; i < num_gsi; i++) {
		if (arb->gsi_info[i].gsi_enabled) {
			panthor_arbiter_gsi_destroy(arb->gsi_info[i].gpu_subinstance);
			arb->gsi_info[i].gpu_subinstance = NULL;
			mutex_destroy(&arb->gsi_info[i].gsi_mutex);
		}
		arb->gsi_info[i].gsi_enabled = false;
	}

	term_slices(arb);

clean_root:
	if (arb->sysfs)
		panthor_arb_sysfs_destroy_root(arb->sysfs);

fail:
	return err;
}

/* Mask representing all the slices */
#define MAX_SLICES_MASK 0xFF
/**
 * gpu_arb_stop_gsi() - Stop GPU subinstances
 * @arb: Internal Arbiter data
 *
 * This function is called to stop enabled GPU subinstances and power off slices
 * for system suspend.
 *
 * Return: 0 on success, or error code
 */
static int gpu_arb_stop_gsi(struct panthor_arb *arb)
{
	int i;

	for (i = 0; i < PANTHOR_AM_PARTITION_COUNT; i++) {
		if (arb->gsi_info[i].gsi_enabled) {
			mutex_lock(&arb->gsi_info[i].gsi_mutex);
			panthor_arbiter_gsi_stop(arb->gsi_info[i].gpu_subinstance);
			mutex_unlock(&arb->gsi_info[i].gsi_mutex);
		}
	}

	return 0;
}

/**
 * gpu_arb_start_gsi() - Restart enabled GPU subinstances
 * @arb: Internal Arbiter data
 *
 * This function is called to restart GPU subinstances for
 * system resume.
 */
static void gpu_arb_start_gsi(struct panthor_arb *arb)
{
	int i;

	for (i = 0; i < PANTHOR_AM_PARTITION_COUNT; i++) {
		if (arb->gsi_info[i].gsi_enabled) {
			mutex_lock(&arb->gsi_info[i].gsi_mutex);
			panthor_arbiter_gsi_start(arb->gsi_info[i].gpu_subinstance);
			mutex_unlock(&arb->gsi_info[i].gsi_mutex);
		}
	}
}

static int stop_gsi(struct panthor_arb_data *arb_data)
{
	struct panthor_arb *arb = arb_from_data(arb_data);

	if (WARN_ON(!arb))
		return -EINVAL;

	if (WARN_ON(!arb->rg_ops))
		return -EINVAL;

	return gpu_arb_stop_gsi(arb);
}

static int start_gsi(struct panthor_arb_data *arb_data)
{
	struct panthor_arb *arb = arb_from_data(arb_data);

	if (WARN_ON(!arb))
		return -EINVAL;

	gpu_arb_start_gsi(arb);

	return 0;
}

/**
 * init_arbiter_data() - Initializes the Arbiter internal data.
 * @arb: Internal Arbiter data
 *
 * Initializes the arbiter internal data with all the common internal data to
 * any Arbiter configuration.
 */
static void init_arbiter_data(struct panthor_arb *arb)
{
	/* Callbacks common to Partition Manager */
	arb->arb_data.ops.gpu_request = gpu_request;
	arb->arb_data.ops.gpu_stopped = gpu_stopped;
	arb->arb_data.ops.register_vm = register_vm;
	arb->arb_data.ops.unregister_vm = unregister_vm;
	arb->arb_data.ops.stop_gsi = stop_gsi;
	arb->arb_data.ops.start_gsi = start_gsi;
}

int arbiter_create(struct device *dev, struct resource_interfaces res,
		   struct panthor_arb_data **arb_data)
{
	struct panthor_arb *arb;
	int err;

	if (!dev || !arb_data) {
		pr_err("%s : Invalid argument.\n", __func__);
		return -EINVAL;
	}

	/* Allocate arbiter instance and initiate fundamental fields */
	arb = devm_kzalloc(dev, sizeof(struct panthor_arb), GFP_KERNEL);
	if (!arb)
		return -ENOMEM;
	arb->dev = dev;
	arb->rg_ops = dev_get_drvdata(arb->dev);

	/* Initialize arbiter data */
	init_arbiter_data(arb);

	/* Initialize arbiter resources */
	err = update_arbiter_resources(arb, res);
	if (err)
		return err;

	*arb_data = &arb->arb_data;
	return 0;
}

void arbiter_destroy(struct device *dev, struct panthor_arb_data *arb_data)
{
	struct panthor_arb *arb;
	u32 i;

	if (WARN_ON(!dev || !arb_data))
		return;

	arb = arb_from_data(arb_data);

	/* Clean-up sysfs */
	if (arb->sysfs)
		panthor_arb_sysfs_free(arb->sysfs);

	/* Clean-up gpu-subinstance info */
	for (i = 0; i < PANTHOR_AM_PARTITION_COUNT; i++) {
		if (arb->gsi_info[i].gsi_enabled) {
			arb->gsi_info[i].gsi_enabled = false;
			panthor_arbiter_gsi_destroy(arb->gsi_info[i].gpu_subinstance);
			arb->gsi_info[i].gpu_subinstance = NULL;
			arb->gsi_info[i].gsi_slices = 0x0;
			arb->gsi_info[i].gsi_access_windows = 0x0;
			mutex_destroy(&arb->gsi_info[i].gsi_mutex);
		}
	}

	/* Clean-up slices and wq */
	for (i = 0; i < PANTHOR_AM_SLICES_COUNT; i++)
		kfree(arb->slices[i]);
}
