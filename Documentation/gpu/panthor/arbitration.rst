.. SPDX-License-Identifier: GPL-2.0+ OR MIT
.. include:: <isonum.txt>

.. raw:: latex

   \newpage

================================
drm/Panthor/Arbitration drivers
================================

.. :Copyright: (C) 2025 ARM Limited. All rights reserved.

.. _panthor-arbitration:

Panthor arbitration
===================

ARM Mali Access Manager GPUs provide hardware-assisted virtualization support
via an additional control layer atop the graphics processing hardware known
as the Access Manager (AM).

Access to the GPU hardware is provided via Access Windows (AW) each of which
contains the necessary registers for job submission as well as a set of
messaging registers for requesting and yielding access to the GPU.

Control and configuration of the Access Manager is performed by a set of
drivers (hereafter referred to as the virtualization stack) that work in
concert to provide time-sliced access to the GPU hardware.

``panthor_arbitration.ko``
    This driver is made up of two hardware control subsystems and contains the
    necessary arbitration logic (also known as the ``arbiter``) to provide
    simple round robin scheduler for switching the GPU between AWs.

    It provides the control subsystems for ``PARTITION_CONTROL`` and
    ``RESOURCE_GROUP`` hardware blocks (``partition-control`` and
    ``resource-group``), which controls assignment of GPU to AWs and handles
    communication between the ``arbiter`` and AWs respectively.

    Each AW that requests for the GPU will be provided ``request_timeout`` ms to
    execute before being requested to stop and yield the GPU to another
    requesting AW. They then have ``yield_timeout`` ms to stop and yield access
    before the AW is forcibly "closed" by the ``PARTITION_CONTROL`` and the GPU
    is assigned to another AW (also known as GPU_LOST).

    GPU_LOST occurs when the AW takes longer than ``yield_timeout`` ms to yield
    access to the GPU. This could be due to taking too long to stop and save
    work on the GPU, meaning that any on-going work would have been lost.

    The ``yield_timeout`` value must account for the time required by the
    current GPU workload to reach a point where it can be paused and yielded.
    Long-running compute workloads can require more time because the compute
    iterators may take longer to become suspendable and save their state.
    Setting this timeout too short can cause the arbiter to report GPU_LOST.

    It also provides the above as configurable parameters via ``module_params``
    and its associated sysfs entries:

    - request_timeout:
        time (ms) before switching to another AW.

    - yield_timeout:
        Max time (ms) for AW to stop and yield access before it is forcibly
        removed.

    It also provides an interface to expand or restrict the number of AWs that
    are being arbitrated. This can be accessed under:

        - ``/sys/bus/platform/devices/[a-f0-9].panthor-arbitration/arbiter.[0-3]/partitions/partition.[0-3]/assigned_access_windows``

    and can be changed by passing a bit mask value between ``0x1`` (for AW0
    only) and ``0xFFFF`` (for all AWs).

    Device Tree bindings:

    - :ref:`panthor_arbitration node <panthor-device-tree-gen5-am-arbitration>`:

.. raw:: latex

   \newpage

AW Switching - Definition
--------------------------

To ensure each AW receives sufficient GPU time, each Panthor instance is
allocated a fixed time slice. When this time slice expires, the arbitration
driver requests that Panthor relinquish the GPU so it can be assigned to the
next AW.

This creates a request-yield interaction between Panthor and the arbitration
driver. Before performing any hardware or firmware access, Panthor must first
request and obtain GPU access from the arbitration driver. When its time slice
ends, the arbitration driver notifies Panthor to suspend all work and yield
the GPU.

The :ref:`GPU request <panthor-arbitration-gpu-request>` and
:ref:`GPU yield <panthor-arbitration-gpu-yield>` mechanisms are integrated into
the runtime PM framework. What this means is GPU request is performed at the
start of the `panthor_resume()` operation, while the message-based yield is
performed at the end of `panthor_suspend()`.

This allows to fully power off the GPU when there is no work. It implies that
the GPU AW HW messaging channel used to request for GPU access is powered down,
the arbitration and system driver (that handles the clks and regulators) are
suspended. As such, to resume communication via the AW HW messaging channel,
runtime PM must resume Panthor's parent devices prior to performing any
register access, resulting in the clks and regulators being re-enabled.

.. note::

    You can refer to the :ref:`Testing AW Switching <panthor-testing-aw-switching>`
    section in the testing chapter for instructions on how to simulate AW
    switching via runtime PM sysfs interface.

.. raw:: latex

   \newpage

.. _panthor-arbitration-gpu-request:

GPU request
^^^^^^^^^^^^

The request operation would be the same regardless of the yield mechanism.

Request flow:

1. PANTHOR: Sends `VM_ARB_GPU_REQUEST` message
2. PANTHOR: Waits for `WINDOW_OPENED` IRQ
3. ARB: Receives `VM_ARB_GPU_REQUEST` message
4. ARB: Adds requesting AW to queue
5. ARB: Issues `PARTITION_COMMAND.WINDOW_OPEN` for first AW in queue
6. ARB: Pop first AW from queue
7. PANTHOR: Receives `WINDOW_OPENED` IRQ
8. PANTHOR: **Resume subsystems**
9. PANTHOR: Access HW/FW

When Panthor calls `pm_runtime_resume_and_get()`, `panthor_resume()` is
called which initiates steps 1. to 7. in the Request Flow above,
then proceeds to resume the rest of the subsystems.

.. raw:: latex

   \newpage

.. _panthor-arbitration-gpu-yield:

GPU Yield
^^^^^^^^^^

There exists two supported mechanisms for to yield the GPU:

1. :ref:`Message-based Yield <panthor-arbitration-gpu-yield-message-based>`
	- Simplest solution
	- Involves multiple context switches between kernel drivers
2. :ref:`YIELD_NOW/YIELD_IDLE commands <panthor-arbitration-gpu-yield-now-idles>`
	- More complex
	- `YIELD_NOW` / `YIELD_IDLE` IRQ received directly by the MCU
		- Saves on CPU scheduling latency
	- FW/MCU-driven yield
	- Panthor cleans up after FW

.. _panthor-arbitration-gpu-yield-message-based:

Message-based Yield flow
~~~~~~~~~~~~~~~~~~~~~~~~~

1.  ARB: Grant timeout expired
2.  ARB: Sends `ARB_VM_GPU_STOP` message
3.  PANTHOR: Receives `ARB_VM_GPU_STOP` message
4.  PANTHOR: **Suspends subsystems**
5.  PANTHOR: Sends `VM_ARB_GPU_STOPPED` message
6.  PANTHOR: Waits for `WINDOW_CLOSED` IRQ
7.  ARB: Receives `VM_ARB_GPU_STOPPED` message
8.  ARB: Issues `PARTITION_COMMAND.WINDOW_CLOSE`
9.  ARB: Receives `PARTITION_RESET_DONE` IRQ
10. PANTHOR: Receives `WINDOW_CLOSED` IRQ

.. _panthor-arbitration-gpu-yield-now-idles:

YIELD_NOW/YIELD_IDLE flow
~~~~~~~~~~~~~~~~~~~~~~~~~~

1. ARB: Grant timeout expired
2. ARB: Issues `PARTITION_COMMAND.YIELD_NOW`
3. FW: Receives `YIELD_NOW` IRQ
4. FW: Suspends CSGs and write out (saves) states
5. FW: Issues `GPU_COMMAND.YIELD_DONE`
6. ARB: Receives `PARTITION_RESET_DONE` IRQ
7. PANTHOR: Receives `WINDOW_CLOSED` IRQ
8. PANTHOR: **Clean-up subsystem states w/o GPU backing**
