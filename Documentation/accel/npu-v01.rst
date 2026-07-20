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
  Allocate a DMA-backed GEM object and return its handle and mmap offset.  A
  single object is limited to 64 MiB and all objects on one device are limited
  to 256 MiB.  Imported dma-buf objects do not count against this local
  allocation limit and must map to a contiguous device-visible IOVA.

``DRM_IOCTL_NPU_V01_SUBMIT``
  Submit one package GEM object and an array of binding GEM handles.  The
  driver constructs the device launch context from the complete binding
  objects.  A file descriptor can own one submitted job until userspace
  consumes its result with ``WAIT``.  The device executes one job at a time,
  but completion releases the hardware slot so a different file descriptor
  can submit before the first client consumes its result.

``DRM_IOCTL_NPU_V01_WAIT``
  Wait for the calling file descriptor's submitted job and return status,
  fault, and performance data.  ``timeout_ns`` is an absolute
  ``CLOCK_MONOTONIC`` deadline, zero polls, and ``-1`` waits indefinitely.
  Interrupted waits retain the job result and are restartable with unchanged
  arguments.  A timed-out wait returns ``-ETIME``.  Device removal completes
  an active wait with ``-ENODEV``.  The driver resets a job that does not
  complete within five seconds and reports ``-ETIMEDOUT`` to its waiter.

All unused flags and padding fields must be zero.  ``SUBMIT`` returns
``-EBUSY`` when the calling file has an unconsumed job or the hardware is
executing another client's job.  Closing a file aborts its active job and
releases all associated GEM references.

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
accesses use the IOMMU stream described by the device tree.  The driver keeps
GEM objects referenced until ``WAIT`` consumes the result or the file closes.
Userspace must not modify package or input buffers, or access output buffers,
while its job is executing.

GEM objects support PRIME import and export.  Before programming the device,
``SUBMIT`` waits for all implicit read and write dependencies on the package
and binding reservations.  Because the package can direct either reads or
writes to any binding, the driver conservatively publishes its completion
fence as a write fence on every object.  Completion, fault, watchdog reset,
file close, and device removal all signal that fence, with an error where
appropriate.

Device removal masks interrupts, resets the device, marks the current job
terminal, and wakes waiters before unregistering the DRM device.  New ioctls
then fail with ``-ENODEV``.
