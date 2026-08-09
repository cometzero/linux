.. SPDX-License-Identifier: GPL-2.0-only

============================
QEMU NPU v0.1 accelerator
============================

The ``npu-v01`` driver supports the experimental functional accelerator
exposed by the QEMU Arm ``virt`` machine with compatible string
``qemu,npu-v0.1``.  It is intended to exercise accelerator software stacks;
it does not represent a physical NPU or provide timing-accurate results.

Userspace interface
===================

The driver creates an accelerator node under ``/dev/accel/``.  Its uAPI is
defined in ``include/uapi/drm/npu_v01_accel.h`` and consists of four ioctls:

``DRM_IOCTL_NPU_V01_QUERY_CAPS``
  Return the uAPI version, device ID, and hardware capability registers.

``DRM_IOCTL_NPU_V01_BO_CREATE``
  Allocate a shmem-backed GEM object and return its handle and mmap offset.  A
  single object is limited to 64 MiB and all objects on one device are limited
  to 256 MiB.  Imported dma-buf objects have a separate 256 MiB device-wide
  limit.  Every submitted object must map to one contiguous device-visible
  IOVA through the platform DMA IOMMU domain.

``DRM_IOCTL_NPU_V01_SUBMIT``
  Submit one package GEM object and an array of binding entries.  Each entry
  specifies a GEM handle, nonzero size, object-relative offset, and mandatory
  ``READ`` and/or ``WRITE`` access.  An optional input timeline syncobj point
  is a job dependency; a required output timeline point is signaled when the
  job finishes.  The driver snapshots the package before queueing it and
  constructs context ABI 2.0 descriptors from the requested binding ranges.
  A file descriptor can own one unconsumed result, while the DRM scheduler
  queues jobs from different file descriptors onto the single hardware slot.

``DRM_IOCTL_NPU_V01_WAIT``
  Wait for the calling file descriptor's submitted job and return status,
  fault, and performance data.  ``timeout_ns`` is an absolute
  ``CLOCK_MONOTONIC`` deadline, zero polls, and ``-1`` waits indefinitely.
  Interrupted waits retain the job result and are restartable with unchanged
  arguments.  A timed-out wait returns ``-ETIME``.  Device removal completes
  an active wait with ``-ENODEV``.  The driver resets a job that does not
  complete within five seconds and reports ``-ETIMEDOUT`` to its waiter.

All unused flags and padding fields must be zero.  ``SUBMIT`` returns
``-EBUSY`` when the calling file has an unconsumed result.  At most 64 jobs may
be pending device-wide.  Closing a file destroys its scheduler entity and
releases its result and associated job resources.  File close and device
removal cancel an unsignaled input timeline dependency before killing the
entity, so teardown does not wait indefinitely for userspace to signal it.

Package interface
=================

Packages are serialized little-endian byte streams.  Their public layouts are
``drm_npu_v01_package_header``, ``drm_npu_v01_package_variant``, and
``drm_npu_v01_func_op`` in the uAPI header.  Userspace must encode every field
as little endian rather than relying on the host byte order.

The 28-byte package header contains:

.. list-table:: Package header
   :header-rows: 1
   :widths: 25 75

   * - Field
     - Requirement
   * - ``magic``
     - ``0x474b504e`` (``NPKG`` in memory).
   * - ``abi_major`` and ``abi_minor``
     - Major must be one and minor must not exceed zero.  A major change is
       incompatible; a higher minor version requires a newer device.
   * - ``flags``
     - Must be zero.
   * - ``variant_count``
     - From one through 64.
   * - ``variant_table_offset``
     - Package-relative offset of a complete array of 32-byte variant entries.
   * - ``metadata_offset``
     - Zero or an offset no greater than ``total_bytes``.  Version 0.1 does not
       interpret metadata.
   * - ``total_bytes``
     - Complete package extent.  It must be at least 28 and no greater than
       the byte count supplied to ``SUBMIT``.

Each 32-byte variant entry gives its ``kind``, ``required_features``, payload
``offset`` and ``bytes``, an ``entry`` offset within that payload, and three
reserved words that must be zero.  Version 0.1 executes the first functional
operation variant whose required features are a subset of
``DRM_NPU_V01_FEATURE_MASK``.  Unknown kinds and variants requiring unsupported
features are skipped.  RV32 ELF and RTL metadata kinds are named for format
extension but are not executable.  The selected bytes beginning at
``offset + entry`` must contain one or more complete 32-byte operations.

Every operation has 16-bit ``opcode`` and ``flags`` fields followed by the
seven 32-bit fields ``dst``, ``src0``, ``src1``, and ``arg0`` through ``arg3``.
``flags`` and ``arg3`` must be zero.

.. list-table:: Functional operations
   :header-rows: 1
   :widths: 20 80

   * - Opcode
     - Field interpretation
   * - ``DRM_NPU_V01_OP_END``
     - All fields other than ``opcode`` must be zero.  Execution stops.
   * - ``DRM_NPU_V01_OP_DMA_LOAD``
     - ``dst`` is a scratchpad byte offset, ``src0`` is a binding index,
       ``src1`` is a binding byte offset, and ``arg0`` is the byte count.
       ``arg1`` and ``arg2`` must be zero.
   * - ``DRM_NPU_V01_OP_DMA_STORE``
     - ``dst`` is a binding index, ``src0`` is a scratchpad byte offset,
       ``src1`` is a binding byte offset, and ``arg0`` is the byte count.
       ``arg1`` and ``arg2`` must be zero.
   * - ``DRM_NPU_V01_OP_IME_MMA_I8``
     - ``dst``, ``src0``, and ``src1`` are scratchpad byte offsets. ``arg0``,
       ``arg1``, and ``arg2`` are the nonzero M, N, and K dimensions.

The matrix operation consumes row-major signed-int8 M-by-K and K-by-N inputs
and writes row-major little-endian signed-int32 M-by-N output.  A stream must
reach ``END``.  One launch is limited to 4096 operations, 64 MiB of operation
DMA, 32768 touched 4-KiB DMA pages, and 16 Mi multiply-accumulates.

The QEMU device also validates all package, binding, scratchpad, and matrix
ranges.  An unknown opcode or invalid field completes with
``DRM_NPU_V01_STATUS_FAULT`` and one of the ``DRM_NPU_V01_FAULT_*`` values from
the uAPI header.  Zero-valued flags and reserved fields are retained for
backward-compatible minor-version extensions; userspace must not use them to
probe unadvertised behavior.

Memory and synchronization
==========================

The platform device is DMA coherent and all package, context, and binding
accesses use the DMA API IOMMU domain described by the device tree.  The driver
requires each shmem or imported buffer to have one DMA segment.  It keeps GEM
objects referenced only until scheduler completion; ``WAIT`` retains a small
status result rather than the job's buffers.  Userspace must still obey the
declared binding access while the job is pending.

GEM objects support PRIME import and export.  Before programming the device,
``SUBMIT`` waits for prior writers before copying the immutable package
snapshot.  Binding dependencies remain asynchronous scheduler dependencies.
Read-only bindings wait for writers and receive a read fence; writable
bindings wait for readers and writers and receive a write fence.  Completion,
fault, watchdog reset, scheduler cancellation, and device removal all signal
the scheduler and output timeline fences, with an error where appropriate.

Device removal masks interrupts, resets the device, marks the current job
terminal, and wakes waiters before unregistering the DRM device.  New ioctls
then fail with ``-ENODEV``.
