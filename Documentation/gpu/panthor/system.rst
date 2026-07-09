.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

==========================
drm/Panthor/System driver
==========================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. _panthor-system:

Panthor system
==============

This driver allows system level control of the Access Manager (AM).
It interfaces with ``AM_SYSTEM`` register page and configure
GPU properties such as:

- PBHA propagate bits
- AMBA write-no-snoop-full-transaction support
- L2C_SLICE_HASH values

It also controls the GPU top-level clk and regulator, to ensure that
the GPU is powered on prior to any register access.

On automotive GPUs, in addition to interfacing with ``AM_SYSTEM``,
the Panthor system driver interfaces with ``AM_ASSIGN``, which controls the
assignment of resources to groups and of groups to buses.

Modules
--------

``panthor_system.ko``
    Provides privileged control and access to the hardware configuration of the
    Access Manager.

    Device Tree bindings:

    - :ref:`panthor_system node <panthor-device-tree-gen5-am-system>`:

.. _panthor-system-always-on:

Panthor system always_on implementation
-----------------------------------------

To ensure that the GPU remains always powered on, we can do the following:

To select:

    .. code-block:: shell

        echo 'on' > /sys/bus/platform/devices/*.panthor-system/power/control

To deselect:

    .. code-block:: shell

        echo 'auto' > /sys/bus/platform/devices/*.panthor-system/power/control
