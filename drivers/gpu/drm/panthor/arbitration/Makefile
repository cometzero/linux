# SPDX-License-Identifier: GPL-2.0 OR MIT
# Copyright 2025 ARM Limited. All rights reserved.

obj-$(CONFIG_DRM_PANTHOR_VIRT) += panthor_arbitration.o
panthor_arbitration-y := \
	panthor_subsystem.o \
	panthor_arbitration_drv.o \
	panthor_arbitration_core.o \
	panthor_partition_control.o \
	panthor_resource_group.o

panthor_arbitration-y += \
	panthor_arbiter_core.o \
	panthor_arbiter_gpu_subinstance.o \
	panthor_arbiter_sysfs.o \
	panthor_arbiter_scheduler_rr.o

INCLUDES = \
	-I$(src)/../include

ccflags-y += $(INCLUDES)
subdir-ccflags-y += $(INCLUDES)
