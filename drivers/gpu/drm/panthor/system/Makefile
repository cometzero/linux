# SPDX-License-Identifier: GPL-2.0 OR MIT
# Copyright 2025 ARM Limited. All rights reserved.

obj-$(CONFIG_DRM_PANTHOR_VIRT) += panthor_system.o
panthor_system-y := \
	panthor_system_drv.o

panthor_system-y += panthor_assign.o

INCLUDES = \
        -I$(src)/../include

ccflags-y += $(INCLUDES)
subdir-ccflags-y += $(INCLUDES)
