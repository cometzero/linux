# SPDX-License-Identifier: GPL-2.0 or MIT

panthor-y := \
	panthor_aw.o \
	panthor_devfreq.o \
	panthor_device.o \
	panthor_devcoredump.o \
	panthor_drv.o \
	panthor_fw.o \
	panthor_fw_common.o \
	panthor_gem.o \
	panthor_gpu.o \
	panthor_gpu_metrics.o \
	panthor_heap.o \
	panthor_hw.o \
	panthor_mmu.o \
	panthor_perf.o \
	panthor_props.o \
	panthor_pwr.o \
	panthor_sched.o \
	panthor_sched_common.o \
	panthor_syncobj.o \
	panthor_trace.o \
	panthor_xgs.o \
	iommu/io-pgtable.o \
	iommu/io-pgtable-arm.o

ifeq ($(CONFIG_DRM_PANTHOR_FW_SCHED), y)
	panthor-y += \
		am/panthor_fw.o \
		am/panthor_sched.o

else
	panthor-y += \
		csf/panthor_fw.o \
		csf/panthor_sched.o

endif

ifdef CONFIG_DRM_PANTHOR_KUNIT_TEST
panthor-y += tests/panthor_kunit_helpers.o
endif

obj-$(CONFIG_DRM_PANTHOR) += panthor.o
obj-$(CONFIG_DRM_PANTHOR_VIRT) += arbitration/
obj-$(CONFIG_DRM_PANTHOR_VIRT) += system/
