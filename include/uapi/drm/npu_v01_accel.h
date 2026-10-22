/* SPDX-License-Identifier: MIT */
#ifndef _UAPI_NPU_V01_ACCEL_H_
#define _UAPI_NPU_V01_ACCEL_H_

#include "drm.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define DRM_NPU_V01_QUERY_CAPS	0x00
#define DRM_NPU_V01_BO_CREATE	0x01
#define DRM_NPU_V01_SUBMIT	0x02
#define DRM_NPU_V01_WAIT	0x03

#define DRM_NPU_V01_UAPI_VERSION	2
#define DRM_NPU_V01_MAX_BINDINGS	256
#define DRM_NPU_V01_MAX_PACKAGE_BYTES	(1U << 20)

#define DRM_NPU_V01_CAP0_HART_COUNT_MASK	0x000000ffU
#define DRM_NPU_V01_CAP0_RVV256		(1U << 8)
#define DRM_NPU_V01_CAP0_IME_I8		(1U << 9)
#define DRM_NPU_V01_CAP0_ASYNC_DMA	(1U << 10)

#define DRM_NPU_V01_CAP1_SPM_MIB_MASK		0x000000ffU
#define DRM_NPU_V01_CAP1_DMA_CHANNELS_MASK	0x0000ff00U
#define DRM_NPU_V01_CAP1_DMA_CHANNELS_SHIFT	8
#define DRM_NPU_V01_CAP1_BARRIERS_MASK		0x00ff0000U
#define DRM_NPU_V01_CAP1_BARRIERS_SHIFT		16

#define DRM_NPU_V01_STATUS_IDLE		(1U << 0)
#define DRM_NPU_V01_STATUS_BUSY		(1U << 1)
#define DRM_NPU_V01_STATUS_DONE		(1U << 2)
#define DRM_NPU_V01_STATUS_FAULT		(1U << 3)

#define DRM_NPU_V01_FAULT_NONE			0
#define DRM_NPU_V01_FAULT_DISABLED		1
#define DRM_NPU_V01_FAULT_BUSY			2
#define DRM_NPU_V01_FAULT_BAD_PACKAGE		3
#define DRM_NPU_V01_FAULT_BAD_CONTEXT		4
#define DRM_NPU_V01_FAULT_BAD_OPCODE		5
#define DRM_NPU_V01_FAULT_SPM_RANGE		6
#define DRM_NPU_V01_FAULT_DMA_TRANSLATION	7
#define DRM_NPU_V01_FAULT_DMA_PERMISSION	8
#define DRM_NPU_V01_FAULT_ABORTED		9
#define DRM_NPU_V01_FAULT_RESOURCE_LIMIT	10

#define DRM_NPU_V01_PACKAGE_MAGIC	0x474b504eU
#define DRM_NPU_V01_PACKAGE_ABI_MAJOR	1
#define DRM_NPU_V01_PACKAGE_ABI_MINOR	0
#define DRM_NPU_V01_PACKAGE_HEADER_BYTES	28
#define DRM_NPU_V01_PACKAGE_VARIANT_BYTES	32
#define DRM_NPU_V01_FUNC_OP_BYTES	32
#define DRM_NPU_V01_MAX_VARIANTS	64
#define DRM_NPU_V01_VARIANT_FUNC_OPS	1
#define DRM_NPU_V01_VARIANT_RV32_ELF	2
#define DRM_NPU_V01_VARIANT_RTL_METADATA	3
#define DRM_NPU_V01_VARIANT_FUNC_OPS_ASYNC	4
#define DRM_NPU_V01_FEATURE_DMA		(1U << 0)
#define DRM_NPU_V01_FEATURE_IME_I8	(1U << 1)
#define DRM_NPU_V01_FEATURE_ASYNC_DMA	(1U << 2)
#define DRM_NPU_V01_FEATURE_MASK		(DRM_NPU_V01_FEATURE_DMA | \
					 DRM_NPU_V01_FEATURE_IME_I8)

#define DRM_NPU_V01_BINDING_READ	(1U << 0)
#define DRM_NPU_V01_BINDING_WRITE	(1U << 1)
#define DRM_NPU_V01_BINDING_ACCESS_MASK	(DRM_NPU_V01_BINDING_READ | \
					 DRM_NPU_V01_BINDING_WRITE)

#define DRM_NPU_V01_OP_END		0
#define DRM_NPU_V01_OP_DMA_LOAD		1
#define DRM_NPU_V01_OP_DMA_STORE	2
#define DRM_NPU_V01_OP_IME_MMA_I8	3
/* Only valid in FUNC_OPS_ASYNC with CAP0_ASYNC_DMA advertised. */
#define DRM_NPU_V01_OP_DMA_LOAD_ASYNC	0x100
#define DRM_NPU_V01_OP_DMA_STORE_ASYNC	0x101
#define DRM_NPU_V01_OP_WAIT		0x102

/**
 * struct drm_npu_v01_package_header - Header of a serialized NPU package.
 * @magic: &DRM_NPU_V01_PACKAGE_MAGIC.
 * @abi_major: Must equal &DRM_NPU_V01_PACKAGE_ABI_MAJOR.
 * @abi_minor: Must not exceed &DRM_NPU_V01_PACKAGE_ABI_MINOR.
 * @flags: Must be zero.
 * @variant_count: Number of variant entries, from one through
 *	&DRM_NPU_V01_MAX_VARIANTS.
 * @variant_table_offset: Package-relative byte offset of the variant table.
 * @metadata_offset: Zero or a package-relative byte offset not greater than
 *	@total_bytes. Metadata is not interpreted by the v0.1 device.
 * @total_bytes: Package extent, not greater than the submitted package size.
 *
 * All fields in the serialized package are little endian. The variant table
 * must fit completely within @total_bytes.
 */
struct drm_npu_v01_package_header {
	__u32 magic;
	__u16 abi_major;
	__u16 abi_minor;
	__u32 flags;
	__u32 variant_count;
	__u32 variant_table_offset;
	__u32 metadata_offset;
	__u32 total_bytes;
};

/**
 * struct drm_npu_v01_package_variant - Serialized package variant entry.
 * @kind: Variant representation kind.
 * @required_features: Required &DRM_NPU_V01_FEATURE_MASK bits.
 * @offset: Package-relative byte offset of the variant payload.
 * @bytes: Byte extent of the variant payload.
 * @entry: Entry byte offset within the variant payload.
 * @reserved: Must be zero.
 *
 * The v0.1 device selects the first &DRM_NPU_V01_VARIANT_FUNC_OPS entry whose
 * required feature bits are supported. Other variant kinds are not executed.
 * The selected operation stream begins at @offset + @entry and its size must
 * be a nonzero multiple of &DRM_NPU_V01_FUNC_OP_BYTES.
 */
struct drm_npu_v01_package_variant {
	__u32 kind;
	__u32 required_features;
	__u32 offset;
	__u32 bytes;
	__u32 entry;
	__u32 reserved[3];
};

/**
 * struct drm_npu_v01_func_op - Serialized functional operation.
 * @opcode: One of &DRM_NPU_V01_OP_END through
 *	&DRM_NPU_V01_OP_IME_MMA_I8.
 * @flags: Must be zero.
 * @dst: Destination binding index or scratchpad byte offset.
 * @src0: First source binding index or scratchpad byte offset.
 * @src1: Second source scratchpad offset or binding byte offset.
 * @arg0: Byte count or matrix M dimension.
 * @arg1: Matrix N dimension, otherwise zero.
 * @arg2: Matrix K dimension, otherwise zero.
 * @arg3: Must be zero.
 *
 * See Documentation/accel/npu-v01.rst for the opcode-specific interpretation
 * of each field. An operation stream must terminate with
 * &DRM_NPU_V01_OP_END.
 */
struct drm_npu_v01_func_op {
	__u16 opcode;
	__u16 flags;
	__u32 dst;
	__u32 src0;
	__u32 src1;
	__u32 arg0;
	__u32 arg1;
	__u32 arg2;
	__u32 arg3;
};

/**
 * struct drm_npu_v01_query_caps - NPU v0.1 capabilities.
 * @uapi_version: Version of this userspace API.
 * @device_id: Value of the DEVICE_ID register.
 * @cap0: Value of the CAP0 register.
 * @cap1: Value of the CAP1 register.
 */
struct drm_npu_v01_query_caps {
	__u32 uapi_version;
	__u32 device_id;
	__u32 cap0;
	__u32 cap1;
};

/**
 * struct drm_npu_v01_bo_create - Create a coherent GEM buffer object.
 * @size: Requested size in bytes; updated to the page-aligned size.
 * @handle: Returned GEM handle.
 * @flags: Must be zero.
 * @mmap_offset: Returned offset for mmap(2).
 */
struct drm_npu_v01_bo_create {
	__u64 size;
	__u32 handle;
	__u32 flags;
	__u64 mmap_offset;
};

/**
 * struct drm_npu_v01_binding - One NPU job buffer binding.
 * @handle: GEM handle.
 * @flags: One or more DRM_NPU_V01_BINDING_* access flags.
 * @offset: Byte offset of the binding within the GEM object.
 * @size: Nonzero byte size of the binding.
 */
struct drm_npu_v01_binding {
	__u32 handle;
	__u32 flags;
	__u64 offset;
	__u64 size;
};

/**
 * struct drm_npu_v01_submit - Submit one NPU package.
 * @bindings: Userspace pointer to an array of &drm_npu_v01_binding.
 * @package_handle: GEM handle containing the NPU package.
 * @package_bytes: Number of valid package bytes.
 * @binding_count: Number of entries at @bindings.
 * @hart_mask: Nonzero subset of the available NPU harts.
 * @flags: Must be zero.
 * @pad: Must be zero.
 * @in_syncobj: Optional timeline syncobj handle to wait on, or zero.
 * @out_syncobj: Timeline syncobj handle signaled on completion.
 * @in_point: Timeline point at @in_syncobj, or zero when it is absent.
 * @out_point: Nonzero timeline point to signal at @out_syncobj.
 *
 * The driver snapshots the package and creates the context ABI 2.0 launch
 * context and binding descriptors before queueing the job. Package ABI 1.0 is
 * independent of the device context ABI.
 */
struct drm_npu_v01_submit {
	__u64 bindings;
	__u32 package_handle;
	__u32 package_bytes;
	__u32 binding_count;
	__u32 hart_mask;
	__u32 flags;
	__u32 pad;
	__u32 in_syncobj;
	__u32 out_syncobj;
	__u64 in_point;
	__u64 out_point;
};

/**
 * struct drm_npu_v01_wait - Wait for the current file's submitted job.
 * @timeout_ns: Absolute CLOCK_MONOTONIC deadline in nanoseconds, 0 to poll,
 *	or -1 to wait indefinitely.
 * @flags: Must be zero.
 * @pad: Must be zero.
 * @status: Final NPU STATUS register value.
 * @fault_code: Final NPU fault code.
 * @fault_iova: IOVA associated with a fault, if available.
 * @perf_cycles: Functional cycle estimate.
 * @perf_dma_bytes: Bytes transferred by DMA operations.
 * @perf_ime_ops: Integer multiply-accumulate count.
 * @perf_stalls: Number of faults observed by the model.
 */
struct drm_npu_v01_wait {
	__s64 timeout_ns;
	__u32 flags;
	__u32 pad;
	__u32 status;
	__u32 fault_code;
	__u64 fault_iova;
	__u64 perf_cycles;
	__u64 perf_dma_bytes;
	__u64 perf_ime_ops;
	__u64 perf_stalls;
};

#define DRM_IOCTL_NPU_V01_QUERY_CAPS \
	DRM_IOR(DRM_COMMAND_BASE + DRM_NPU_V01_QUERY_CAPS, \
		struct drm_npu_v01_query_caps)
#define DRM_IOCTL_NPU_V01_BO_CREATE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_V01_BO_CREATE, \
		 struct drm_npu_v01_bo_create)
#define DRM_IOCTL_NPU_V01_SUBMIT \
	DRM_IOW(DRM_COMMAND_BASE + DRM_NPU_V01_SUBMIT, \
		struct drm_npu_v01_submit)
#define DRM_IOCTL_NPU_V01_WAIT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NPU_V01_WAIT, \
		 struct drm_npu_v01_wait)

#if defined(__cplusplus)
}
#endif

#endif /* _UAPI_NPU_V01_ACCEL_H_ */
