/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 ARM Limited. All rights reserved. */

/*
 * Part of the Mali reference arbiter
 */

#ifndef _PANTHOR_ARBITER_H_
#define _PANTHOR_ARBITER_H_

#include <linux/types.h>

/*
 * VM_UNASSIGNED is used to indicate that no VM has that GPU or partition
 * assigned to at that moment.
 */
#define VM_UNASSIGNED -1

#define PANTHOR_AM_PARTITION_COUNT 4
#define PANTHOR_AM_SLICES_COUNT 8
#define PANTHOR_AM_ACCESS_WINDOW_COUNT 16

/* Forward Declarations */
struct panthor_arb_data;
struct panthor_vm_data;
struct panthor_vm_priv_data;
struct panthor_arb_priv_data;
struct device;
struct vm_assign_ops;
struct repartition_ops;
struct workqueue_struct;
struct work_struct;

/**
 * struct vm_assign_interface - GPU to VM assign interfaces
 * @if_id: Interface index associated with the GPU or partition assing device.
 *         Used when multiple VM assign interfaces are available, usually when
 *         hardware separation is supported.
 * @dev:   VM interface device.
 * @ops:   VM assign exposed operations.
 *
 * Struct which contains the public GPU to VM assign interfaces. This is what
 * defines all the information needed by the Arbiter to interact with the
 * assign devices.
 * These interfaces are used by the arbiter to assign the GPU or the partition
 * to a specific VM.
 */
struct vm_assign_interface {
	u32 if_id;
	struct device *dev;
	struct vm_assign_ops *ops;
};

/**
 * struct repartition_interface - Repartition interfaces
 * @if_id: Interface index associated with the repartition device. Used when
 *         multiple repartition interfaces are available.
 * @dev:   Repartition device.
 * @ops:   Repartition exposed operations.
 *
 * Struct which contains the public Repartition interfaces. This is what
 * defines all the information needed by the Arbiter to interact with the
 * Repartition devices.
 * These interfaces are used by the arbiter to rearrange slices in different
 * partitions. Only available when hardware separation is supported.
 */
struct repartition_interface {
	u32 if_id;
	struct device *dev;
	struct repartition_ops *ops;
};

/**
 * struct panthor_vm_ops - Functions provided by the VMs
 */
struct panthor_vm_ops {
	/**
	 * @gpu_stop: Callback to request that VM must stop using GPU.
	 *            vm - Opaque pointer to the VM data passed by the backend
	 *                 during registration.
	 *            gsi - GPU subinstance ID that correlates to partition control
	 *                  index.
	 */
	void (*gpu_stop)(struct panthor_vm_priv_data *vm, u32 gsi);

	/**
	 * @gpu_lost: Callback to notify that GPU_LOST has occurred.
	 *            vm - Opaque pointer to the VM data passed by the backend
	 *                 during registration.
	 *            gsi - GPU subinstance ID that correlates to partition control
	 *                  index.
	 */
	void (*gpu_lost)(struct panthor_vm_priv_data *vm, u32 gsi);
};

/**
 * struct vm_assign_ops - VM assign callbacks
 *
 * This struct contains the VM assign callbacks. It is used by the Arbiter to
 * assign, unassign or check the VMs that currently have a GPU or partition
 * assigned to.
 */
struct vm_assign_ops {
	/**
	 * @assign_vm: Callback to assign GPU or Partition to a given VM.
	 *             dev -   Pointer to the VM assign interface device.
	 *             vm_id - VM ID to assign the GPU or Partition to.
	 *             Returns
	 *             0	- successful.
	 *             -EINVAL	- invalid argument.
	 *             -ENODEV	- expected interface not available.
	 *             -EIO	- failed with hardware fault.
	 *             -EFAULT	- failed with software fault.
	 *
	 *             After this function completes, the GPU or partition will be
	 *             assigned to the active VM and ready to be accessed.
	 *             This is a blocking function which should not be called
	 *             concurrently for the same device from different threads.
	 */
	int (*assign_vm)(struct device *dev, u32 vm_id);

	/**
	 * @unassign_vm: Callback to remove the assignment of the GPU or Partition
	 *               from the currently VM it is assigned to.
	 *               dev - Pointer to the VM assign interface device.
	 *               Returns
	 *               0		- successful.
	 *               -EINVAL	- invalid argument.
	 *               -ENODEV	- expected interface not available.
	 *               -EIO		- failed with hardware fault.
	 *
	 *               After this function completes, the GPU or partition will be
	 *               unassigned from the VM that currently has access to it.
	 *               This is a blocking function which should not be called
	 *               concurrently for the same device from different threads.
	 */
	int (*unassign_vm)(struct device *dev);

	/**
	 * @get_assigned_vm: Callback to get the VM which the GPU or Partition is
	 *                   assigned to.
	 *                   dev - Pointer to the VM assign interface device.
	 *                   vm_id - Pointer to variable to receive the VM ID which
	 *                   the GPU or Partition is assigned to or VM_UNASSIGNED
	 *                   if no VM has access to it.
	 *                   Returns
	 *                   0		- successful.
	 *                   -EINVAL	- invalid argument.
	 *                   -ENODEV	- expected interface not available.
	 *                   -EIO	- failed with hardware fault.
	 *
	 *                   Get the VM which the GPU or Partition is assigned to. The
	 *                   get_assigned_vm callback is optional and may be NULL.
	 */
	int (*get_assigned_vm)(struct device *dev, s32 *vm_id);
	/**
	 * @yield_idle: Callback to request the VM currently assigned to a Partition or GPU
	 *              to yield as soon as it becomes idle.
	 *              dev - Pointer to the interface device that assigns partitions.
	 *              Returns
	 *              0		- successful.
	 *              -EINVAL	- invalid argument.
	 *              -ENODEV	- expected interface not available.
	 *              -ECANCELED - aborted due to currently unassigned GPU or Partition.
	 *
	 *              The yield_idle callback is optional and may be NULL.
	 *              This is a non-blocking function, i.e., it does not wait until
	 *              the partition is yielded.
	 */
	int (*yield_idle)(struct device *dev);
	/**
	 * @yield_now: Callback to request the VM currently assigned to a Partition or GPU
	 *             to yield immediately.
	 *             dev - Pointer to the interface device that assigns partitions.
	 *             Returns
	 *             0		- successful.
	 *             -EINVAL	- invalid argument.
	 *             -ENODEV	- expected interface not available.
	 *             -ECANCELED - aborted due to currently unassigned GPU or Partition.
	 *
	 *             The yield_now callback is optional and may be NULL.
	 *             This is a non-blocking function, i.e., it does not wait until
	 *             the partition is yielded.
	 */
	int (*yield_now)(struct device *dev);
};

/**
 * struct repartition_ops - Repartition Callbacks
 *
 * This struct contains callbacks for repartitioning. It is used by the arbiter
 * to interface with the partition control subsystem.
 */
struct repartition_ops {
	/**
	 * @assign_slices: Assign slices to the partition.
	 * @dev:      Pointer to the partition config module device.
	 * @slices:   Bit mask of slices to configure
	 *            (bit0=slice0, bit1=slice1,...)
	 *
	 * After this function completes, the specified slices will be assigned
	 * to the partition.
	 * The function call is blocking and should not be called concurrently
	 * for the same device from different threads
	 *
	 * Return:
	 * * 0		- success.
	 * * -EINVAL	- invalid argument.
	 * * -ENODEV	- expected interface not available.
	 * * -EIO	- failed with hardware fault.
	 */
	int (*assign_slices)(struct device *dev, u32 slices);
};

struct resource_group_ops {
	/**
	 * @get_slice_shader_count: Get the shader core count for a slice.
	 * @dev -          Pointer to the resource group device.
	 * @slice_idx -    Slice index.
	 * @shader_count - Pointer to variable to receive the shader core count.
	 *
	 * Return:
	 * * 0		- success.
	 * * -EINVAL	- invalid argument.
	 * * -ENODEV	- expected interface not available.
	 */
	int (*get_slice_shader_count)(struct device *dev, u8 slice_idx, u8 *shader_count);

	/**
	 * @get_slice_nx_count: Get the NX count for a slice.
	 * @dev -       Pointer to the resource group device.
	 * @slice_idx - Slice index.
	 * @nx_count -  Pointer to variable to receive the NX count.
	 *
	 * Return:
	 * * 0		- success.
	 * * -EINVAL	- invalid argument.
	 * * -ENODEV	- expected interface not available.
	 */
	int (*get_slice_nx_count)(struct device *dev, u8 slice_idx, u8 *nx_count);
	/**
	 * @get_slice_mask: Get the slice mask.
	 * @dev -  Pointer to the resource group module device.
	 * @mask - Pointer to variable to receive the mask.
	 *
	 * Gets a bitmap, of 1 bit per slice, of the slices assigned to this
	 * Resource Group.
	 *
	 * Return:
	 * * 0		- success.
	 * * -EINVAL	- invalid argument.
	 * * -ENODEV	- expected interface not available.
	 * * -EIO	- failed with hardware fault.
	 */
	int (*get_slice_mask)(struct device *dev, u32 *mask);

	/**
	 * @get_partition_mask: Get the partition mask.
	 * @dev -  Pointer to the resource group module device.
	 * @mask - Pointer to variable to receive the mask.
	 *
	 * Gets a bitmap, of 1 bit per partition, of the partitions assigned to
	 * this Resource Group.
	 *
	 * Return:
	 * * 0		- success.
	 * * -EINVAL	- invalid argument.
	 * * -ENODEV	- expected interface not available.
	 * * -EIO	- failed with hardware fault.
	 */
	int (*get_partition_mask)(struct device *dev, u32 *mask);

	/**
	 * @get_aw_mask: Get the Access Window mask.
	 * @dev -  Pointer to the resource group module device.
	 * @mask - Pointer to variable to receive the mask.
	 *
	 * Gets a bitmap, of 1 bit per Access Window, of the Access Windows
	 * assigned to this Resource Group.
	 *
	 * Return:
	 * * 0		- success.
	 * * -EINVAL	- invalid argument.
	 * * -ENODEV	- expected interface not available.
	 * * -EIO	- failed with hardware fault.
	 */
	int (*get_aw_mask)(struct device *dev, u32 *mask);
};

/**
 * struct panthor_arb_ops - Functions provided by the Arbiter
 */
struct panthor_arb_ops {
	/**
	 * @arb_reg_assign_if: Callback to register VM assign interface.
	 *                     arb_data - Arbiter public data exposed
	 *                                (see panthor_arb_data).
	 *                     vm_assign - GPU to VM assign interfaces.
	 *                     Returns
	 *                     0	- successful.
	 *                     -EINVAL	- invalid argument.
	 *                     -ENODEV	- expected interface not available.
	 *                     -EFAULT	- assign interface already registered.
	 *
	 *                     Register a VM assign interface to be used by the Arbiter
	 *                     to assign a GPU or Partition to a specific VM. If
	 *                     hardware separation is not supported, just the interface
	 *                     index zero (see vm_assign_interface) should be
	 *                     registered.
	 */
	int (*arb_reg_assign_if)(struct panthor_arb_data *arb_data,
				 struct vm_assign_interface vm_assign);
	/**
	 * @arb_unreg_assign_if: Callback to unregister VM assign interface.
	 *                       arb_data - Arbiter public data exposed
	 *                                  (see panthor_arb_data).
	 *                       if_id -    Index of the interface to be unregistered.
	 *                                  Should be zero in case hardware separation
	 *                                  is not supported.
	 *
	 *                       Unregister the VM assign interface of index if_id from
	 *                       the Arbiter. If hardware separation is not supported,
	 *                       just the interface index zero (see
	 *                       vm_assign_interface) should have been registered
	 *                       (see arb_reg_assign_if).
	 */
	void (*arb_unreg_assign_if)(struct panthor_arb_data *arb_data, u32 if_id);

	/**
	 * @register_vm: Callback to register a VM comms device.
	 *               arb_data - Arbiter public data exposed (see panthor_arb_data).
	 *               vm_info - The VM info data populated by caller
	 *                         (see panthor_vm_data).
	 *               vm - Opaque pointer to the private VM data used by the
	 *                    backend to identify the VMs. The Arbiter must pass
	 *                    this pointer back in the VM callbacks every time it
	 *                    needs to communicate to this VM being registered by
	 *                    this function.
	 *               arb_vm - Opaque pointer to the private Arbiter VM data used
	 *                        by the Arbiter to identify and work with each VM.
	 *                        This is populated by the Arbiter in this function.
	 *                        The backend must pass this pointer back in the
	 *                        Arbiter callbacks every time the VM being registered
	 *                        here needs to communicate with the Arbiter.
	 *                Returns
	 *                0		- successful.
	 *                -EINVAL	- invalid argument.
	 *                -ENOMEM	- out of memory.
	 *
	 *                This function must be called first before a VM comms device
	 *                instance can use the arbiter functionality.
	 */
	int (*register_vm)(struct panthor_arb_data *arb_data, struct panthor_vm_data *vm_info,
			   struct panthor_vm_priv_data *vm, struct panthor_arb_priv_data **arb_vm);

	/**
	 * @unregister_vm: Callback to unregister a VM comms device.
	 *                 arb_vm - Opaque pointer to the Arbiter VM data populated by
	 *                          the arbiter during registration.
	 *
	 *                 This function must be called before the VM comms device is
	 *                 unloaded to sever the connection.
	 */
	void (*unregister_vm)(struct panthor_arb_priv_data *arb_vm);

	/**
	 * @gpu_request: Callback to request GPU time.
	 *               arb_vm - Opaque pointer to the Arbiter VM data populated by
	 *                        the arbiter during registration.
	 *
	 *               Called by a VM comms device to request GPU time. The Arbiter
	 *               should respond when ready with a callback to gpu_granted.
	 */
	void (*gpu_request)(struct panthor_arb_priv_data *arb_vm);

	/**
	 * @gpu_stopped: Callback to indicate that a VM KBase driver is in a
	 *               stopped state and GPU is not being used.
	 *               arb_vm - Opaque pointer to the Arbiter VM data populated by
	 *                        the arbiter during registration.
	 *               req_again - VM has work pending and still wants the GPU
	 *
	 *               VM must no longer use the GPU once this function has been
	 *               called until gpu_granted has been called by the Arbiter.
	 */
	void (*gpu_stopped)(struct panthor_arb_priv_data *arb_vm, bool req_again);

	/**
	 * @stop_gsi: Callback for Arbiter to stop all GPU sub-instances on System suspend.
	 *            @arb_data: Arbiter public data exposed (see panthor_arb_data).
	 *            Returns:  0 on success. -EINVAL on failure.
	 */
	int (*stop_gsi)(struct panthor_arb_data *arb_data);

	/**
	 * @start_gsi: Callback for Arbiter to start the GPU sub-instances on System resume.
	 *             @arb_data: Arbiter public data exposed (see panthor_arb_data).
	 *             Returns:  0 on success. -EINVAL on failure.
	 */
	int (*start_gsi)(struct panthor_arb_data *arb_data);
};

/**
 * struct panthor_arb_data - Arbiter data
 * @ops:  Arbiter exposed operations.
 *
 * Struct which contains the public arbiter data. This data needs to be exposed
 * to the backend and it can be done via:
 * 1 - If the arbiter driver use the probe mechanism, it must set it as its
 * device data on any platform config devices using dev_set_drvdata() so that it
 * can be retrieved by using dev_get_drvdata().
 * 2 - If the arbiter driver does not use the probe mechanism, it must return a
 * pointer to this data on the arbiter_create() function (see below).
 */
struct panthor_arb_data {
	struct panthor_arb_ops ops;
};

/**
 * struct panthor_vm_data - VM data
 * @dev: Communication device associated with the VM.
 * @id:  VM ID to identify the VM.
 * @ops: VM exposed operations.
 *
 * Struct which contains the public VM data. This is what defines a VM to the
 * Arbiter. When a register_vm() callback is called by the backend module it
 * must pass this VM data as a parameter (see register_vm) to expose to the
 * Arbiter the VM information to be registered.
 */
struct panthor_vm_data {
	struct device *dev;
	u32 id;
	struct panthor_vm_ops ops;
};

/**
 * struct resource_interfaces - Resources interfaces
 * @num_if:      Number of interfaces available from the resources.
 * @vm_assign:   VM to GPU assign interfaces.
 * @repartition: Repartition interfaces.
 *
 * Struct which contains the collection of all the resources related
 * interfaces. It is used for grouping the relevant interfaces when
 * they are associated. When hardware separation is supported for example
 * each partition has its VM assign and Repartition interface.
 */
struct resource_interfaces {
	u32 num_if;
	struct vm_assign_interface **vm_assign;
	struct repartition_interface **repartition;
};

/**
 * arbiter_destroy() - Release the resources of the arbiter device
 * @dev:      Device that contains the arbiter instance. This could either be a
 *            dedicated virtual device for the arbiter or contained in the
 *            platform-specific virtualization device, such as resource group driver
 * @arb_data: Public arbiter data exposed to the backend module.
 *
 * This function is called when the device is removed to free up all the
 * resources, except those allocated through devres. Therefore, to ensure
 * that all arbiter resources are released, this function must be followed
 * by an accompanying call to platform_device_unregister(dev).
 *
 */
void arbiter_destroy(struct device *dev, struct panthor_arb_data *arb_data);

/**
 * arbiter_create() - Creates an arbiter instance
 * @dev:      Device that contains the arbiter instance. This could either be a
 *            dedicated virtual device for the arbiter or contained in the
 *            platform-specific virtualization device, such as resource group driver
 * @res:      Resources interfaces. If the vm_assign interface is NULL, the
 *            Arbiter considers that there is no hardware support through
 *            partition manager. In this case the interfaces to register and
 *            unregister the vm_assign interfaces is set by the Arbiter.
 * @arb_data: Arbiter public data populated by the arbiter to expose its
 *            information to the backend
 *
 * This function is an alternative mechanism to create the arbiter instance.
 * The arbiter can either be a standalone device or it can be instantiated as
 * part of an existing device. Therefore, this function is the interface that
 * allows an existing device to instantiate the Arbiter.
 *
 * This function is not required in case the Arbiter is instantiated using the
 * probe mechanism. In this case all the necessary data can be accessed via the
 * device tree.
 *
 * If this function fails then a call to platform_device_unregister(dev) must
 * be made to release any arbiter resources that may have been allocated using
 * devres.
 *
 * Return:
 * * 0		- success.
 * * -EINVAL	- invalid argument.
 * * -ENODEV	- expected interface not available.
 * * -EFAULT	- failed with software fault.
 * * -EIO	- failed with hardware fault.
 * * -ENOMEM	- out of memory.
 */
int arbiter_create(struct device *dev, struct resource_interfaces res,
		   struct panthor_arb_data **arb_data);

static inline int arbiter_register_vm(struct panthor_arb_data *arb_data,
				      struct panthor_vm_data *vm_info,
				      struct panthor_vm_priv_data *vm_priv,
				      struct panthor_arb_priv_data **arb_vm)
{
	return arb_data->ops.register_vm(arb_data, vm_info, vm_priv, arb_vm);
}

static inline void arbiter_unregister_vm(struct panthor_arb_data *arb_data,
					struct panthor_arb_priv_data *arb_vm)
{
	arb_data->ops.unregister_vm(arb_vm);
}

static inline void arbiter_gpu_stopped(struct panthor_arb_data *arb_data,
				       struct panthor_arb_priv_data *arb_vm)
{
	arb_data->ops.gpu_stopped(arb_vm, false);
}

static inline void arbiter_gpu_request(struct panthor_arb_data *arb_data,
				       struct panthor_arb_priv_data *arb_vm)
{
	arb_data->ops.gpu_request(arb_vm);
}

static inline int arbiter_stop_gsi(struct panthor_arb_data *arb_data)
{
	return arb_data->ops.stop_gsi(arb_data);
}

static inline int arbiter_start_gsi(struct panthor_arb_data *arb_data)
{
	return arb_data->ops.start_gsi(arb_data);
}

static inline int vm_assign_yield_now(struct vm_assign_interface *assign)
{
	return assign->ops->yield_now(assign->dev);
}

#endif /* _PANTHOR_ARBITER_H_ */
