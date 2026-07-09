# SPDX-License-Identifier: GPL-2.0 or MIT
# Copyright 2024 ARM Limited. All rights reserved.

panthor_governor-y += \
	panthor_governor_drv.o \
	panthor_governor_device.o \
	panthor_governor_core_mask.o \
	panthor_governor_ipa.o \
	panthor_governor_ipa_control.o \
	panthor_governor_ipa_power.o \
	panthor_governor_trace.o

ifeq ($(CONFIG_DRM_PANTHOR_GOVERNOR_TEST),y)
CFLAGS_panthor_governor_ipa_control.o := -O0
endif

obj-$(CONFIG_DRM_PANTHOR_GOVERNOR) += panthor_governor.o

obj-$(CONFIG_DRM_PANTHOR_GOVERNOR_TEST) += tests/
