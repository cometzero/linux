.. SPDX-License-Identifier: GPL-2.0-only

============================
NPU v0.1 virtual accelerator
============================

The ``npu-v01`` driver supports the experimental functional accelerator
exposed by the QEMU Arm ``virt`` machine and the opt-in gem5 Zena platform
with compatible string ``qemu,npu-v0.1``.  It is intended to exercise accelerator software stacks;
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

The QEMU platform device is DMA coherent; the gem5 device is non-coherent.
All package, context, and binding accesses use the DMA API IOMMU domain
described by the device tree.  The driver
requires each shmem or imported buffer to have one DMA segment.  It keeps GEM
objects referenced only until scheduler completion; ``WAIT`` retains a small
status result rather than the job's buffers.  Userspace must still obey the
declared binding access while the job is pending.

Coherent devices support PRIME import and export.  Non-coherent devices reject
both operations with ``-EOPNOTSUPP``: cross-device DMA-BUF CPU ownership is not
yet supported.  Before programming the device,
``SUBMIT`` waits for prior writers before copying the immutable package
snapshot.  Binding dependencies remain asynchronous scheduler dependencies.
Read-only bindings wait for writers and receive a read fence; writable
bindings wait for readers and writers and receive a write fence.  Completion,
fault, watchdog reset, scheduler cancellation, and device removal all signal
the scheduler and output timeline fences, with an error where appropriate.

Non-coherent local BOs are persistently mapped before the handle is exposed
and immediately synchronized for CPU ownership.  This avoids a first mapping
cache operation while a queued job is still waiting for its dependencies.
The scheduler transfers each distinct BO to device ownership with
``dma_sync_sgtable_for_device(..., DMA_BIDIRECTIONAL)`` after dependencies have
completed.  Completion transfers all submitted BOs back to CPU ownership
before signaling either the hardware fence or the user-visible result.
Whole-object synchronization also covers duplicate binding ranges without
conflicting direction changes.  Applications must not access submitted BOs
until completion, including read-only input BOs on a non-coherent platform.

The driver uses threaded completion/fault IRQs serialized with launch and
reset by a mutex.  RESET is asynchronous: ``STATUS.BUSY`` remains asserted
until the device has stopped issuing and retired every accepted DMA request
and SRAM/MAC event.  Probe, launch, watchdog recovery, active cancellation,
and removal wait for this boundary before launching another job or releasing
its DMA ownership.  The polling loop sleeps, never holds a spinlock, and
reports a stalled reset every five seconds.  If hardware never retires its
requests, teardown deliberately waits and retains DMA resources; returning
success or freeing a live IOVA would permit DMA into released memory.

Device removal rejects new work, cancels queued input dependencies, drains
active work and wakes waiters before releasing the scheduler.  New ioctls
fail with ``-ENODEV``.  The runtime model must honor the RESET BUSY contract;
a permanently wedged device requires a platform-level reset or shutdown.

Optional asynchronous package variant
======================================

A backend may advertise ``DRM_NPU_V01_CAP0_ASYNC_DMA`` (CAP0 bit 10).
Only such a backend accepts variant kind 4, ``FUNC_OPS_ASYNC``, with required
feature bit 2, ``ASYNC_DMA``.  This is a separate variant; kind 1 retains its
serial semantics and its existing feature mask.  The Linux driver transports
both packages unchanged, while the backend validates the advertised feature
and variant.  QEMU's original NPU does not advertise or execute this extension.

In kind 4, ``DMA_LOAD_ASYNC`` (0x100) and ``DMA_STORE_ASYNC`` (0x101) retain the
legacy ``dst/src0/src1/arg0`` address and size fields.  ``arg1`` selects R0=0 or
R1=1 for LOAD, or W0=2 for STORE.  ``arg2`` names a completion token 0 through 7.
``flags`` and ``arg3`` remain zero.  ``WAIT`` (0x102) uses only ``arg0`` as a
nonzero eight-bit token mask; every other field must be zero.  A token cannot
be reused before WAIT consumes it.  END drains all outstanding operations.
Channel serialization and SRAM hazards are enforced by the device, not by
reinterpreting reserved fields in the legacy variant.
