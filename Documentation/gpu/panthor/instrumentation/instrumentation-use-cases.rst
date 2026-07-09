.. SPDX-License-Identifier: GPL-2.0 or MIT
.. include:: <isonum.txt>

===================================
 Panthor instrumentation use-cases
===================================

:Copyright: |copy| 2026 ARM Limited. All rights reserved.

This document explains how to use selected Panthor-related kernel
and firmware trace points to derive higher-level metrics.

Metrics Summary
===============

The following table summarizes the metrics covered in this document, what each
metric represents, and which trace points are used to derive it.

While some metrics are triggered by/begin from userspace, only kernel-side
trace points are covered in this document.

.. list-table:: Metrics
   :header-rows: 1
   :widths: 24 36 40

   * - Metric name
     - Description
     - Trace points
   * - :ref:`Submission latency with active GPU queue`
     - Time from a graphics submission in userspace to the point where firmware
       enables the relevant hardware command-stream interface for an already
       active GPU queue.
     - ``panthor_csffw_tl_event_cs_user_db``

       ``panthor_csffw_tl_event_cshwif_state_change``
   * - :ref:`Submission latency with inactive GPU queue`
     - Time from a graphics submission in userspace to the point where firmware
       enables the relevant hardware command-stream interface after the queue
       group has first been scheduled onto a CSG slot.
     - ``panthor_csffw_tl_event_csg_state_change``

       ``panthor_csffw_tl_event_cshwif_state_change``
   * - :ref:`Preemption latency without CSG suspension`
     - Time from a graphics submission in userspace to the point where firmware
       reassigns and enables a CSHWIF (which was previously assigned to another
       queue) to the flushed queue.
     - ``panthor_csffw_tl_event_cs_user_db``

       ``panthor_csffw_tl_event_cshwif_state_change``
   * - :ref:`GPU suspend latency`
     - Time from the GPU idle IRQ being handled in the kernel to completion of
       runtime suspend, including firmware GPU suspend and final power-down.
     - ``panthor_fw_update_reqs fn:sched_process_gpu_idle_event_locked``

       ``panthor_device_power_runtime_suspend_begin``

       ``panthor_device_fw_gpu_suspend_begin``

       ``panthor_fw_update_reqs fn:panthor_am_fw_gpu_suspend``

       ``panthor_csffw_tl_event_cshwif_state_change``

       ``panthor_device_fw_gpu_suspend_end``

       ``panthor_device_power_suspend_begin``

       ``panthor_device_power_runtime_suspend_end``
   * - :ref:`GPU resume latency`
     - Time from the kernel requesting the GPU device to resume execution in
       the device resume callback, until the first command queues resume
       execution.
     - ``panthor_device_power_resume_begin``

       ``panthor_fw_update_reqs fn:panthor_am_fw_mcu_set_active``

       ``panthor_device_fw_start``

       ``panthor_device_fw_enabled``

       ``panthor_fw_update_reqs fn:panthor_am_fw_init_global_iface``

       ``panthor_device_power_resume_end``

       ``panthor_fw_update_reqs fn:csg_slot_process_load_jasid_event_locked``

       ``panthor_csffw_tl_event_cshwif_state_change``

Example Manual Calculations
===========================

.. _Submission latency with active GPU queue:

Submission latency with active GPU queue
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Overview
--------

This use-case measures warm submission latency for an already active command
queue. A queue flush results in the user doorbell being rung for that queue.

Flow of events
--------------

* Userspace starts flushing the queues for this submission.

* ``910024828800 CSFFW None panthor_csffw_tl_event_cs_user_db dev:68100000.gpu,recorded_timestamp:910024932555,cycle_counter:799092064,csg:0,cs:2``

  * Firmware receives a user doorbell for ``CSG0/CSI2``.

* ``910025103980 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:910025990585,cycle_counter:799105766,cshwif:2,tl_cshwif_state:1,csg:0,cs:2``

  * Firmware enables the ``CSHWIF2`` for ``CSG0/CSI2``.

The ``fbo_name``, ``csg``, ``cs`` and ``cshwif`` values are content-specific.
They can remain unchanged across runs in under a controlled test environment,
but otherwise they'd need to be determined at run-time.

.. _CSHWIF states:

CSHWIF states
-------------

The ``tl_cshwif_state`` field currently maps to the following firmware-internal
states:

* ``0``: disabled
* ``1``: enabled
* ``2``: halted
* ``3``: disabling
* ``4``: pausing
* ``5``: paused

.. note::

   These CSHWIF state values are subject to change.

.. _Submission latency with inactive GPU queue:

Submission latency with inactive GPU queue
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Overview
--------

This use-case measures cold submission latency for a command queue that is not
currently scheduled on the GPU. Flushing the queue causes the kernel to program
the queue group to a CSG slot first, before this CSG and its CSIs start
executing.

Cold submission could happen for a queue group that has never been scheduled
onto the GPU, or one that has previously been preempted/suspended.

Flow of events
--------------

* Userspace starts flushing the queues for this submission.

* ``526246451200 CSFFW None panthor_csffw_tl_event_csg_state_change dev:68100000.gpu,recorded_timestamp:526246966906,cycle_counter:49706550,csg:0,csg_state:1``

  * ``CSG0``'s state changes to ``ENABLING``, following host's ``CSG_START`` request.

* ``526247070700 CSFFW None panthor_csffw_tl_event_csg_state_change dev:68100000.gpu,recorded_timestamp:526248036325,cycle_counter:49737549,csg:0,csg_state:5``

  * ``CSG0``'s state changes to ``ENABLED``.

* ``526248204780 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:526249131164,cycle_counter:49794248,cshwif:0,tl_cshwif_state:1,csg:0,cs:3``

  * Firmware enables the ``CSHWIF0`` for ``CSG0/CSI3``.

:ref:`CSHWIF states`

CSG states
----------

The ``csg_state`` field currently maps to the following firmware-internal
states:

* ``0``: disabling
* ``1``: enabling
* ``2``: suspending
* ``3``: terminating
* ``4``: protm_suspending
* ``5``: enabled
* ``6``: disabled

.. note::

   These CSG state values are subject to change.

.. _Preemption latency without CSG suspension:

Preemption latency without CSG suspension
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Overview
--------

This use-case measures the preemption latency when a command queue being flushed
causes the CSHWIF (previously assigned to another active command queue) to be
reassigned to the flushed queue.

As Panthor firmware scheduler supports a large number of hardware CSG slots,
this scenario only covers the case where the CSGs for the involved queues have
already been programmed onto the GPU. Preemption that triggers CSG suspension
is rare on production systems and thus is not covered.

Flow of events
--------------

* Userspace starts flushing the queues for this submission.

* ``563840252020 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:563840831327,cycle_counter:9553300361,cshwif:0,tl_cshwif_state:4,csg:84,cs:3``

  * ``CSG84/CSI3`` starts being preempted, as its ``CSHWIF0``'s state is changed to ``PAUSING``

* ``563846105380 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:563847243435,cycle_counter:9553593023,cshwif:0,tl_cshwif_state:5,csg:84,cs:3``

  * ``CSHWIF0`` reaches the paused state for ``CSG84/CSI3``.

* ``563846490660 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:563847265096,cycle_counter:9553612276,cshwif:0,tl_cshwif_state:0,csg:84,cs:3``

  * ``CSHWIF0`` is disabled and detached from ``CSG84/CSI3``.

* ``563846666000 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:563847269276,cycle_counter:9553621096,cshwif:0,tl_cshwif_state:1,csg:61,cs:2``

  * ``CSHWIF0`` is enabled for ``CSG61/CSI2``, which marks the start of execution for this queue.

.. _GPU suspend latency:

GPU suspend latency
~~~~~~~~~~~~~~~~~~~

Overview
--------

This use-case measures the time taken to suspend the GPU after it becomes idle
to the point where the GPU is powered down.

Flow of events
--------------

* ``17252042499929 KS None panthor_fw_update_reqs fn:sched_process_gpu_idle_event_locked,in_reg:req,req:787712,val:67896576``

  * The Panthor KMD starts processing the GPU IDLE IRQ.

* ``17252042531769 KS None panthor_device_power_runtime_suspend_begin dev:68100000.gpu``

  * Once the GPU IDLE IRQ has been handled and the GPU is marked as idle by the
    Panthor KMD: the kernel would invoke run-time suspend after a hysteresis
    period.

* ``17252042749652 KS None panthor_device_fw_gpu_suspend_begin dev:68100000.gpu``

  * The Panthor KMD requests the FW to suspend the GPU.

* ``17252053206220 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:17252054117667,cycle_counter:802503380,cshwif:2,tl_cshwif_state:4,csg:69,cs:2``

  * The FW pauses execution for ``CSG69/CSI2``.

* ``17252063248980 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:17252064218228,cycle_counter:803005532,cshwif:2,tl_cshwif_state:5,csg:69,cs:2``

  * ``CSHWIF2`` for ``CSG69/CSI2`` reaches the ``PAUSED`` state.

* ``17252063415360 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:17252064222988,cycle_counter:803013796,cshwif:2,tl_cshwif_state:0,csg:69,cs:2``

  * ``CSHWIF2`` is disabled.

* ``17252064496531 KS None panthor_device_fw_gpu_suspend_end dev:68100000.gpu``

  * The FW finished suspending the GPU and transitions to HALTED state.

* ``17252066066290 KS None panthor_device_power_suspend_begin dev:68100000.gpu``

  * The Panthor KMD starts powering down the rest of the GPU hardware
    components.

* ``17252066884119 KS None panthor_device_power_runtime_suspend_end dev:68100000.gpu``

  * Runtime suspend completes.

:ref:`CSHWIF states`

.. _GPU resume latency:

GPU resume latency
~~~~~~~~~~~~~~~~~~

Overview
--------

This use-case measures the time taken from the run-time device resume callback
until the first GPU command queue resumes execution.

Flow of events
--------------

* ``17252091277270 KS None panthor_device_power_resume_begin dev:68100000.gpu``

  * The device resume callback is invoked by the kernel.

* ``17252092906050 KS None panthor_fw_update_reqs fn:panthor_am_fw_mcu_set_active,in_reg:req,req:67907840,val:67895552``

  * The Panthor KMD sets the GPU state to ACTIVE, in preparation for resuming
    the FW.

* ``17252092912550 KS None panthor_device_fw_start dev:68100000.gpu``

  * The Panthor KMD starts enabling the FW.

* ``17252094235665 KS None panthor_device_fw_enabled dev:68100000.gpu``

  * The FW finishes booting.

* ``17252094246786 KS None panthor_fw_update_reqs fn:panthor_am_fw_init_global_iface,in_reg:req,req:67895552,val:67895552``

  * The Panthor KMD requests FW global initialisation.

* ``17252094272946 KS None panthor_device_power_resume_end dev:68100000.gpu``

  * The GPU has been fully resumed and is ready to execute.

* ``17252101518872 KS None panthor_fw_update_reqs fn:csg_slot_process_load_jasid_event_locked,in_reg:req,req:67108865,val:1``

  * The Panthor KMD starts allocating an address space for the context needing
    to be resumed.

* ``17252106826020 CSFFW None panthor_csffw_tl_event_cshwif_state_change dev:68100000.gpu,recorded_timestamp:17252107047998,cycle_counter:2000395,cshwif:0,tl_cshwif_state:1,csg:82,cs:3``

  * ``CSHWIF0`` has been assigned to ``CSG82/CSI3`` and has started execution.

:ref:`CSHWIF states`
