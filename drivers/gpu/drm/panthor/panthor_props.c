// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2024 ARM Limited. All rights reserved. */
#include <linux/iommu.h>
#include <linux/types.h>

#include <drm/drm_managed.h>

#include "panthor_device.h"
#include "panthor_gpu.h"
#include "panthor_hw.h"
#include "panthor_props.h"
#include "panthor_regs.h"

/* ARCH 10.x */

static void panthor_props_arch_10_x_init_info(struct panthor_device *ptdev)
{
	unsigned int i;

	ptdev->gpu_info.csf_id = gpu_read(ptdev, GPU_CSF_ID);
	ptdev->gpu_info.gpu_rev = gpu_read(ptdev, GPU_REVID);
	/*
	 * CORE_FEATURES was added in 10.10 in a previously reserved register, we can just read it
	 * and it will return 0 for older architectures.
	 */
	ptdev->gpu_info.core_features = gpu_read(ptdev, GPU_CORE_FEATURES);
	ptdev->gpu_info.l2_features = gpu_read(ptdev, GPU_L2_FEATURES);
	ptdev->gpu_info.tiler_features = gpu_read(ptdev, GPU_TILER_FEATURES);
	ptdev->gpu_info.mem_features = gpu_read(ptdev, GPU_MEM_FEATURES);
	ptdev->gpu_info.mmu_features = gpu_read(ptdev, GPU_MMU_FEATURES);
	ptdev->gpu_info.thread_features = gpu_read(ptdev, GPU_THREAD_FEATURES);
	ptdev->gpu_info.max_threads = gpu_read(ptdev, GPU_THREAD_MAX_THREADS);
	ptdev->gpu_info.thread_max_workgroup_size = gpu_read(ptdev, GPU_THREAD_MAX_WORKGROUP_SIZE);
	ptdev->gpu_info.thread_max_barrier_size = gpu_read(ptdev, GPU_THREAD_MAX_BARRIER_SIZE);
	ptdev->gpu_info.coherency_features = gpu_read(ptdev, GPU_COHERENCY_FEATURES);
	for (i = 0; i < 4; i++)
		ptdev->gpu_info.texture_features[i] = gpu_read(ptdev, GPU_TEXTURE_FEATURES(i));
}

static void panthor_props_arch_10_x_parse_props(struct panthor_device *ptdev)
{
	struct panthor_props *props = ptdev->props;
	struct drm_panthor_gpu_info *info = &ptdev->gpu_info;

	props->shader_core_count = hweight64(info->shader_present);
	props->mmu_va_bits = GPU_MMU_FEATURES_VA_BITS(info->mmu_features);
	props->mmu_pa_bits = GPU_MMU_FEATURES_PA_BITS(info->mmu_features);
	props->mmu_as_count = hweight32(info->as_present);
	props->l2_line_size = GPU_L2_FEATURES_LINE_SIZE(info->l2_features);

	/* On 32-bit kernels, the VA space is limited by the io_pgtable_ops abstraction,
	 * which passes iova as an unsigned long. Patch the mmu_features to reflect this
	 * limitation.
	 */
	if (props->mmu_va_bits > BITS_PER_LONG) {
		props->mmu_va_bits = BITS_PER_LONG;
		info->mmu_features &= ~GENMASK(7, 0);
		info->mmu_features |= BITS_PER_LONG;
	}
}

static void panthor_props_arch_10_x_get_present_regs(struct panthor_device *ptdev)
{
	ptdev->gpu_info.as_present = gpu_read(ptdev, GPU_AS_PRESENT);
	ptdev->gpu_info.shader_present = gpu_read64(ptdev, GPU_SHADER_PRESENT);
	ptdev->gpu_info.tiler_present = gpu_read64(ptdev, GPU_TILER_PRESENT);
	ptdev->gpu_info.l2_present = gpu_read64(ptdev, GPU_L2_PRESENT);
}

/* ARCH 11.8.x */

static void panthor_props_arch_11_8_init_info(struct panthor_device *ptdev)
{
	panthor_props_arch_10_x_init_info(ptdev);

	ptdev->gpu_info.gpu_features = gpu_read64(ptdev, GPU_FEATURES);
}

static void panthor_props_arch_11_8_parse_props(struct panthor_device *ptdev)
{
	panthor_props_arch_10_x_parse_props(ptdev);
}

static void panthor_props_arch_11_8_get_present_regs(struct panthor_device *ptdev)
{
	panthor_props_arch_10_x_get_present_regs(ptdev);
}

/* ARCH 14.8.x */

static void panthor_props_arch_14_8_init_info(struct panthor_device *ptdev)
{
	panthor_props_arch_11_8_init_info(ptdev);
}

static void panthor_props_arch_14_8_parse_props(struct panthor_device *ptdev)
{
	panthor_props_arch_11_8_parse_props(ptdev);
}

static void panthor_props_arch_14_8_get_present_regs(struct panthor_device *ptdev)
{
	ptdev->gpu_info.as_present = gpu_read(ptdev, GPU_AS_PRESENT);
	ptdev->gpu_info.l2_present = gpu_read64(ptdev, PWR_CTRL_REG(ptdev, PWR_L2_PRESENT));
	ptdev->gpu_info.tiler_present = gpu_read64(ptdev, PWR_CTRL_REG(ptdev, PWR_TILER_PRESENT));
	ptdev->gpu_info.shader_present = gpu_read64(ptdev, PWR_CTRL_REG(ptdev, PWR_SHADER_PRESENT));
	ptdev->gpu_info.neural_present = gpu_read64(ptdev, PWR_CTRL_REG(ptdev, PWR_NEURAL_PRESENT));
}

/* ARCH 15.x */

static void panthor_props_arch_15_x_init_info(struct panthor_device *ptdev)
{
	u64 revidr, l2_features, texture_features;

	revidr = gpu_read64(ptdev, DISCOVER_REVIDR);
	ptdev->gpu_info.gpu_rev = lower_32_bits(revidr);
	ptdev->gpu_info.gpu_rev_hi = upper_32_bits(revidr);

	ptdev->gpu_info.gpu_features = gpu_read64(ptdev, DISCOVER_GPU_FEATURES);

	l2_features = gpu_read64(ptdev, DISCOVER_L2_FEATURES);
	ptdev->gpu_info.l2_features = lower_32_bits(l2_features);
	ptdev->gpu_info.l2_features_hi = upper_32_bits(l2_features);

	texture_features = gpu_read64(ptdev, DISCOVER_TEXTURE_FEATURES);
	ptdev->gpu_info.texture_features[0] = lower_32_bits(texture_features);
	ptdev->gpu_info.texture_features[1] = upper_32_bits(texture_features);

	ptdev->gpu_info.thread_features = gpu_read(ptdev, DISCOVER_THREAD_FEATURES);
	ptdev->gpu_info.max_threads = gpu_read(ptdev, DISCOVER_THREAD_MAX_THREADS);
	ptdev->gpu_info.thread_num_active_granularity =
		gpu_read(ptdev, DISCOVER_THREAD_NUM_ACTIVE_GRANULARITY);

	/* The following _HI registers do not contain any information */
	ptdev->gpu_info.mem_features = gpu_read(ptdev, DISCOVER_MEM_FEATURES);
	ptdev->gpu_info.mmu_features = gpu_read(ptdev, DISCOVER_MMU_FEATURES);
	ptdev->gpu_info.coherency_features = gpu_read(ptdev, DISCOVER_AMBA_FEATURES);
	ptdev->gpu_info.tiler_features = gpu_read(ptdev, DISCOVER_TILER_FEATURES);
	ptdev->gpu_info.core_features = gpu_read(ptdev, DISCOVER_CORE_FEATURES);

	/* TODO: PRFCNT_FEATURES */
	/* TODO: DOORBELL_FEATURES */
}

static void panthor_props_arch_15_x_patch_gpu_id(struct panthor_device *ptdev)
{
	struct drm_panthor_gpu_info *info = &ptdev->gpu_info;
	u64 gpu_id64;

	bool const rtu_present =
		!!(info->gpu_features & GPU_FEATURES_RAY_TRAVERSAL);
	bool const neural_present =
		!!(info->gpu_features & GPU_FEATURES_NX);

	u8 product_major;

	/* Override product major based on shader cores, rtu and Neural Accelerator availability.
	 * This is to work around a GPU HW bug where hardware does not update GPU_ID
	 * based on the number of shader cores and/or NX/RTU availability.
	 */
	if (ptdev->props->shader_core_count >= 10 && rtu_present && neural_present)
		product_major = 0;
	else if (ptdev->props->shader_core_count >= 6)
		product_major = 1;
	else
		product_major = 3;

	gpu_id64 = ((u64)info->gpu_id_hi << 32) | info->gpu_id;

	gpu_id64 = (gpu_id64 & ~GPU2_PROD_MAJOR_MAKE(0xFF)) |
		   GPU2_PROD_MAJOR_MAKE(product_major);

	panthor_hw_gpu_parse_gpu_id(ptdev, gpu_id64);
}

static void panthor_props_arch_15_x_parse_props(struct panthor_device *ptdev)
{
	struct panthor_props *props = ptdev->props;
	struct drm_panthor_gpu_info *info = &ptdev->gpu_info;

	props->shader_core_count = hweight64(info->shader_present);
	props->mmu_va_bits = GPU_MMU_FEATURES_VA_BITS(info->mmu_features);
	props->mmu_pa_bits = GPU_MMU_FEATURES_PA_BITS(info->mmu_features);
	props->mmu_as_count = MMU_FEATURES_AS_COUNT(info->mmu_features);
	info->as_present = (1U << props->mmu_as_count) - 1;
	props->l2_line_size = GPU_L2_FEATURES_LINE_SIZE(info->l2_features);

	if (panthor_hw_has_issue(ptdev, PANTHOR_HW_ISSUE_3935038))
		panthor_props_arch_15_x_patch_gpu_id(ptdev);
}

static void panthor_props_arch_15_x_get_present_regs(struct panthor_device *ptdev)
{
	/* AS_PRESENT is removed and reserved in 15.x we can just read it and get 0 */
	panthor_props_arch_14_8_get_present_regs(ptdev);
	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_MULTIPARTITION)) {
		ptdev->gpu_info.max_shader_count = hweight64(ptdev->gpu_info.shader_present);
		ptdev->gpu_info.max_nx_count = hweight64(ptdev->gpu_info.neural_present);
	}
}



static char *panthor_props_get_gpu_name(struct panthor_device *ptdev)
{
	struct panthor_gpu_id *gpu_id = &ptdev->gpu_id;
	bool const ray_intersection =
		!!(ptdev->gpu_info.gpu_features & GPU_FEATURES_RAY_INTERSECTION);
	bool const neural_present =
		!!(ptdev->gpu_info.gpu_features & GPU_FEATURES_NX);

	switch (gpu_id->product_id) {
	case GPU_PRODUCT_ID_MAKE(10, 2):
		return "Mali-G710";
	case GPU_PRODUCT_ID_MAKE(10, 7):
		return "Mali-G610";
	case GPU_PRODUCT_ID_MAKE(10, 3):
		return "Mali-G510";
	case GPU_PRODUCT_ID_MAKE(10, 4):
		return "Mali-G310";
	case GPU_PRODUCT_ID_MAKE(11, 2):
		if (ptdev->props->shader_core_count > 10 && ray_intersection)
			return "Mali-G715-Immortalis";
		else if (ptdev->props->shader_core_count >= 7)
			return "Mali-G715";

		fallthrough;
	case GPU_PRODUCT_ID_MAKE(11, 3):
		return "Mali-G615";
	case GPU_PRODUCT_ID_MAKE(12, 0):
		if (ptdev->props->shader_core_count >= 10 && ray_intersection)
			return "Mali-G720-Immortalis";
		else if (ptdev->props->shader_core_count >= 6)
			return "Mali-G720";

		fallthrough;
	case GPU_PRODUCT_ID_MAKE(12, 1):
		return "Mali-G620";
	case GPU_PRODUCT_ID_MAKE(13, 0):
		if (ptdev->props->shader_core_count >= 10 && ray_intersection)
			return "Mali-G925-Immortalis";
		else if (ptdev->props->shader_core_count >= 6)
			return "Mali-G725";

		fallthrough;
	case GPU_PRODUCT_ID_MAKE(13, 1):
		return "Mali-G625";
	case GPU_PRODUCT_ID_MAKE(14, 0):
		return "Mali-G1-Ultra";
	case GPU_PRODUCT_ID_MAKE(14, 1):
		return "Mali-G1-Premium";
	case GPU_PRODUCT_ID_MAKE(14, 3):
		return "Mali-G1-Pro";
	case GPU_PRODUCT_ID_MAKE(15, 0):
		return "Mali-G2-Ultra-NX";
	case GPU_PRODUCT_ID_MAKE(15, 1):
		if (neural_present)
			return "Mali-G2-Premium-NX";

		return "Mali-G2-Premium";
	case GPU_PRODUCT_ID_MAKE(15, 3):
		if (neural_present)
			return "Mali-G2-Pro-NX";

		return "Mali-G2-Pro";
	case GPU_PRODUCT_ID_MAKE(15, 5):
		return "Mali-TMEX";
	}

	return "(Unknown Mali GPU)";
}

static void panthor_props_show_info(struct panthor_device *ptdev)
{
	struct panthor_gpu_id *gpu_id = &ptdev->gpu_id;
	const char *tiler_geom_tag = "Tiler";
	const char *tiler_geom_present_tag = "tiler_present";


	drm_info(&ptdev->base, "%s id 0x%x major 0x%x minor 0x%x status 0x%x",
		 panthor_props_get_gpu_name(ptdev), gpu_id->arch_id,
		 gpu_id->version_major, gpu_id->version_minor,
		 gpu_id->version_status);

	drm_info(&ptdev->base,
		 "Features: L2:%#x %s:%#x Mem:%#x MMU:%#x AS:%#x",
		 ptdev->gpu_info.l2_features,
		 tiler_geom_tag, ptdev->gpu_info.tiler_features,
		 ptdev->gpu_info.mem_features,
		 ptdev->gpu_info.mmu_features,
		 ptdev->gpu_info.as_present);

	if (panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_NX))
		drm_info(&ptdev->base,
			 "shader_present=0x%0llx l2_present=0x%0llx %s=0x%0llx neural_present=0x%0llx",
			 ptdev->gpu_info.shader_present,
			 ptdev->gpu_info.l2_present,
			 tiler_geom_present_tag, ptdev->gpu_info.tiler_present,
			 ptdev->gpu_info.neural_present);
	else
		drm_info(&ptdev->base,
			 "shader_present=0x%0llx l2_present=0x%0llx %s=0x%0llx",
			 ptdev->gpu_info.shader_present,
			 ptdev->gpu_info.l2_present,
			 tiler_geom_present_tag, ptdev->gpu_info.tiler_present);
}

int panthor_props_load(struct panthor_device *ptdev)
{
	switch (ptdev->hw->arch_id & ptdev->hw->arch_mask) {
	case GPU_ARCH_ID_MAKE(15, 14, 0):
	case GPU_ARCH_ID_MAKE(15, 8, 0):
	case GPU_ARCH_ID_MAKE(15, 0, 0):
		panthor_props_arch_15_x_init_info(ptdev);
		panthor_props_arch_15_x_get_present_regs(ptdev);
		panthor_props_arch_15_x_parse_props(ptdev);
		break;
	case GPU_ARCH_ID_MAKE(14, 8, 0):
		panthor_props_arch_14_8_init_info(ptdev);
		panthor_props_arch_14_8_get_present_regs(ptdev);
		panthor_props_arch_14_8_parse_props(ptdev);
		break;
	case GPU_ARCH_ID_MAKE(13, 8, 0):
		fallthrough;
	case GPU_ARCH_ID_MAKE(12, 8, 0):
		fallthrough;
	case GPU_ARCH_ID_MAKE(11, 8, 0):
		panthor_props_arch_11_8_init_info(ptdev);
		panthor_props_arch_11_8_get_present_regs(ptdev);
		panthor_props_arch_11_8_parse_props(ptdev);
		break;
	case GPU_ARCH_ID_MAKE(10, 0, 0):
		panthor_props_arch_10_x_init_info(ptdev);
		panthor_props_arch_10_x_get_present_regs(ptdev);
		panthor_props_arch_10_x_parse_props(ptdev);
		break;
	default:
		drm_err(&ptdev->base, "Unknown id 0x%x", ptdev->hw->arch_id);
		return -EINVAL;
	}

	panthor_props_show_info(ptdev);

	return 0;
}

static bool check_ram_direct_map(struct panthor_device *ptdev)
{
	struct iommu_domain *domain;

	domain = iommu_get_domain_for_dev(ptdev->base.dev);
	if (!domain || domain->type == IOMMU_DOMAIN_IDENTITY)
		return true;

	return false;
}

static int panthor_props_coherency_init(struct panthor_device *ptdev)
{
	int gpu_coherency_features;

	BUILD_BUG_ON(GPU_COHERENCY_NONE != DRM_PANTHOR_GPU_COHERENCY_NONE);
	BUILD_BUG_ON(GPU_COHERENCY_ACE_LITE != DRM_PANTHOR_GPU_COHERENCY_ACE_LITE);
	BUILD_BUG_ON(GPU_COHERENCY_ACE != DRM_PANTHOR_GPU_COHERENCY_ACE);

	/* Start with no coherency, and update it if the device is flagged coherent. */
	ptdev->gpu_info.selected_coherency = GPU_COHERENCY_NONE;

	ptdev->coherent = device_get_dma_attr(ptdev->base.dev) == DEV_DMA_COHERENT;

	ptdev->ram_is_direct_mapped = check_ram_direct_map(ptdev);

	/**
	 * WA to make DMA not skip cache sync operations when coherency is enabled.
	 * This is needed to allow non-coherent GPU mappings or uncached CPU mappings
	 * when coherency is enabled.
	 * WA can't be used if IOMMU is configured in non-identity mode as clearing
	 * of the 'dma_coherent' flag would effectively result in shareability being
	 * disabled because of the way IOMMU driver sets up the stage 1 PTEs.
	 */
	if (ptdev->ram_is_direct_mapped) {
#ifdef CONFIG_ARM64
		ptdev->base.dev->dma_coherent = false;
#endif
		ptdev->base.dev->dma_skip_sync = false;
	}

	/* We read the gpu_coherency_features as gpu_info.coherency_features hasn't
	 * been loaded yet.
	 */
	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER))
		gpu_coherency_features = gpu_read(ptdev, GPU_COHERENCY_FEATURES);
	else
		gpu_coherency_features = gpu_read(ptdev, DISCOVER_AMBA_FEATURES);

	gpu_coherency_features &= GPU_COHERENCY_PROT_BIT(ACE_LITE);

	/* Check if the ACE-Lite coherency protocol is actually supported by the GPU.
	 * ACE protocol has never been supported for command stream frontend GPUs.
	 */
	if (ptdev->coherent && !gpu_coherency_features) {
		drm_err(&ptdev->base, "ACE-Lite requested, unsupported by GPU");
		return -EOPNOTSUPP;
	}

	ptdev->gpu_info.selected_coherency =
			ptdev->coherent ? DRM_PANTHOR_GPU_COHERENCY_ACE_LITE :
					  DRM_PANTHOR_GPU_COHERENCY_NONE;

	if (!panthor_hw_has_feature(ptdev, PANTHOR_HW_FEATURE_GPU_DISCOVER)) {
		panthor_gpu_coherency_set(ptdev);
		ptdev->gpu_info.selected_coherency = gpu_read(ptdev, GPU_COHERENCY_PROTOCOL);

		if (ptdev->coherent &&
		    ptdev->gpu_info.selected_coherency != DRM_PANTHOR_GPU_COHERENCY_ACE_LITE) {
			drm_err(&ptdev->base, "Coherency could not be set");
			return -EINVAL;
		}
	}

	drm_info(&ptdev->base, "System coherency is set to %s",
		 ptdev->gpu_info.selected_coherency == DRM_PANTHOR_GPU_COHERENCY_ACE_LITE ?
		 "ACE-LITE" : "NONE");

	return 0;
}

int panthor_props_init(struct panthor_device *ptdev)
{
	struct panthor_props *props;
	int ret;

	props = drmm_kzalloc(&ptdev->base, sizeof(*props), GFP_KERNEL);
	if (!props)
		return -ENOMEM;

	ptdev->props = props;

	ret = panthor_props_coherency_init(ptdev);
	if (ret)
		return ret;

	return panthor_props_load(ptdev);
}

#if IS_ENABLED(CONFIG_DRM_PANTHOR_KUNIT_TEST)
#include "tests/mocks/panthor_mock_props.c"
#include "tests/panthor_props.c"
#endif
