.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

=========================================
drm/Panthor driver - Modules Installation
=========================================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. note::

   * The firmware binary for upstream is located in linux-firmware repository.
   * The firmware binary for downstream is delivered as part of the proprietary Driver by Arm.
   * As the new GPUs support land upstream, the firmware binary will be made available in
     linux-firmware repository.

.. _panthor-modules-10.8-to-14.8:

GPU Architecture 10.8 to 14.8
=============================

.. note::

   * References to GPU Architectures 10.8 to 14.8 are inherited from upstream code
   * Support is provided by mainline Linux kernel only.
   * Arm does not provide official support for GPU Architecture 10.8 to 14.8
     in the Downstream delivery.

You must have defined the device tree nodes as per the :ref:`device tree (10.8 to 14.8) <panthor-device-tree-10.8-to-14.8>`.

Install the firmware binary, e.g:

.. code-block:: shell

        install -D -m644 mali-csffw.bin /lib/firmware/arm/mali/arch10.8/mali-csffw.bin

Install the module, e.g:

.. code-block:: shell

        insmod panthor

For more details about the module parameters:

.. code-block:: shell

        modinfo panthor

.. raw:: latex

   \newpage

.. _panthor-modules-15.8+:

GPU Architecture 15.8+
======================

You must have defined the device tree nodes as per the :ref:`device tree (15.8+) <panthor-device-tree-15.8+>`.

Special care must be taken to ensure the modules are loaded in the correct order,
as per the :ref:`architecture diagram (15.8+) <panthor-architecture-diagram-15.8+>`.

Refer to :ref:`device tree dependencies (15.8+) <panthor-device-tree-dependencies-15.8+>` for the device node dependencies.

Install the firmware binary, e.g:

.. code-block:: shell

        install -D -m644 mali-csffw.bin /lib/firmware/arm/mali/arch15.8/mali-csffw.bin

Install the module, e.g:

.. code-block:: shell

        insmod panthor-system.ko
        insmod panthor-governor.ko
        insmod panthor-arbitration.ko # OPTIONAL: request_timeout=1000 yield_timeout=1000

        #
        # Optional step to restrict access of the GPU to AW0 and AW1.
        # The default value is 0xFF, which gives access to AW0-15.
        #
        echo 0x3 > /sys/bus/platform/devices/[a-f0-9].panthor-arbitration/arbiter.[0-3]/partitions/partition.[0-3]/assigned_access_windows

        insmod panthor.ko

.. note::

   For more details about ``request_timeout`` and ``yield_timeout``, refer to
   :ref:`panthor_arbitration <panthor-arbitration>`.

For more details about the module parameters:

.. code-block:: shell

        modinfo panthor-system
        modinfo panthor-governor
        modinfo panthor-arbitration
        modinfo panthor
