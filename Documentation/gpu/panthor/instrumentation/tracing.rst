.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

===============================
 drm/Panthor driver - Tracing
===============================

.. :Copyright: (C) 2025 ARM Limited. All rights reserved.

.. _panthor-tracing:

Implementer's guide
====================

* Each trace must be prefaced with the pattern ``panthor_<scope>_<group>_`` within the top-level namespace.

    * The scope differentiates context of the tracepoint and can be one of two values:
        * ``vm``: The tracepoint applies to one of the userspace created contexts.
        * ``device``: The tracepoint applies to no contexts, instead to the device.
    * The groups refer to the various subsystems across Panthor KMD and FW.
        * Some examples of this include ``power`` for power management and ``mem`` for memory related traces.

* Each trace must start with the identifier of the source driver.

    * For panthor, the current traces use the base physical address of the register mapping, which
      must be unique for every driver.
    * For supporting Mali drivers (such as the GPU Governor and virtualization drivers), this may use the device name via ``dev_name(dev)``.

* Each tracepoint must contain uniquely identifying information about the subsystem/object it is tracking.

    * For example, BO tracking must contain information about the related VM.
    * If there is no uniquely identifying information for that object, the base pointer may be used
      as long as it is hashed via ``hash_ptr`` or an equivalent mechanism.

* Each tracepoint must correspond to **one** event only.

* Each tracepoint must **not** store pointers to driver-local data, if those pointers must be
  de-referenced for the string formatting of the print.

    * The traces are stored in a binary format and formatted only when a read is issued to the
      appropriate tracefs node.
    * Userspace controls the timing of this read, and may invoke a use-after-free if this is done
      after the driver is unloaded.

.. raw:: latex

   \newpage

Unstable tracepoints
====================

Tracepoints under the ``*_unstable`` namespace are provided for internal development purposes with
no guarantees of backward or forward compatibility, and may be changed at any point without prior
warning. Userspace tooling is free to rely on them at their own risk.

Stable tracepoints
==================

Stable tracepoints under the ``panthor`` namespace are tracepoints with the added guarantee of cross-
release compatibility. Once added, these tracepoints must be modified only additively, and may not
be deprecated without a plan for a suitable replacement. Further details will be added when the
stability guarantees are themselves stabilized.

All stable tracepoints must be documented when they are added, and the documentation must additionally
contain the expected semantics of the tracepoints and expected state machines.

.. raw:: latex

   \newpage

Definitions
===========
.. kernel-doc:: drivers/gpu/drm/panthor/am/panthor_trace_dsync.h
.. kernel-doc:: drivers/gpu/drm/panthor/arbitration/panthor_arbitration_trace.h
.. kernel-doc:: drivers/gpu/drm/panthor/governor/panthor_governor_trace.h
.. kernel-doc:: drivers/gpu/drm/panthor/panthor_trace_defs.h
.. kernel-doc:: drivers/gpu/drm/panthor/panthor_trace_power.h
.. kernel-doc:: drivers/gpu/drm/panthor/system/panthor_system_trace.h
