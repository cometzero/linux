.. SPDX-License-Identifier: GPL-2.0 or MIT
.. include:: <isonum.txt>

=====================
 drm/Panthor driver
=====================

:Copyright: (C) 2025 ARM Limited. All rights reserved.

.. _panthor-introduction:

Introduction
============

The drm/panthor driver supports the Command Stream Frontend (CSF),
and Access Manager (AM) architectures of the Mali GPU, targeting GPUs
in the Valhall and Arm 5th Generation GPU architecture series of GPUs,
including the Immortalis variants.

.. raw:: latex

   \newpage

.. raw:: latex

   \tiny

.. literalinclude:: ../../../README

.. raw:: latex

   \normalsize

.. _panthor-support-matrix:

Panthor Supported GPUs
=======================

The following table lists the GPUs supported by the drm/panthor driver.

Legend:
 - Upstream: Supported in mainline Linux kernel
 - Downstream: Supported in downstream kernel releases delivered by Arm

.. list-table::

  * - Product
    - Compatible
    - GPU Arch
    - Support

  * - Mali-G310
    - arm,mali-valhall-csf
    - 10.12
    - Upstream

  * - Mali-G510
    - arm,mali-valhall-csf
    - 10.10
    - Upstream

  * - Mali-G610
    - arm,mali-valhall-csf
    - 10.8
    - Upstream

  * - Mali-G615
    - arm,mali-valhall-csf
    - 11.8
    - Upstream

  * - Mali-G620
    - arm,mali-valhall-csf
    - 12.8
    - Upstream

  * - Mali-G625
    - arm,mali-valhall-csf
    - 13.8
    - Upstream

  * - Mali-G710
    - arm,mali-valhall-csf
    - 10.8
    - Upstream

  * - Mali-G715
    - arm,mali-valhall-csf
    - 11.8
    - Upstream

  * - Mali-G715-Immortalis
    - arm,mali-valhall-csf
    - 11.8
    - Upstream

  * - Mali-G720
    - arm,mali-valhall-csf
    - 12.8
    - Upstream

  * - Mali-G720-Immortalis
    - arm,mali-valhall-csf
    - 12.8
    - Upstream

  * - Mali-G725
    - arm,mali-valhall-csf
    - 13.8
    - Upstream

  * - Mali-G925-Immortalis
    - arm,mali-valhall-csf
    - 13.8
    - Upstream

  * - Mali-G1-Pro
    - arm,mali-valhall-csf
    - 14.8
    - Upstream

  * - Mali-G1-Premium
    - arm,mali-valhall-csf
    - 14.8
    - Upstream

  * - Mali-G1-Ultra
    - arm,mali-valhall-csf
    - 14.8
    - Upstream

  * - Mali-G2-Pro
    - arm,mali-gen5-am
    - 15.8
    - Downstream

  * - Mali-G2-Pro-NX
    - arm,mali-gen5-am
    - 15.8
    - Downstream

  * - Mali-G2-Premium
    - arm,mali-gen5-am
    - 15.8
    - Downstream

  * - Mali-G2-Premium-NX
    - arm,mali-gen5-am
    - 15.8
    - Downstream

  * - Mali-G2-Ultra-NX
    - arm,mali-gen5-am
    - 15.8
    - Downstream

  * - Mali-TMEX
    - arm,mali-gen5-am
    - 15.14
    - Downstream


.. raw:: latex

   \newpage

.. _panthor-architecture-diagram:

Panthor Architecture Diagram
=============================

.. _panthor-architecture-diagram-10.8-to-14.8:

GPU Architecture 10.8 to 14.8
-----------------------------

.. note::

   * References to GPU Architectures 10.8 to 14.8 are inherited from upstream code
   * Support is provided by mainline Linux kernel only.
   * Arm does not provide official support for GPU Architecture 10.8 to 14.8
     in the Downstream delivery.

HW Components
^^^^^^^^^^^^^^

The Access Manager consists of the following hardware components:

``GPU``
    Underlying GPU HW that performs graphics processing.

SW Components
^^^^^^^^^^^^^^

``panthor.ko``
    This is the main Mali GPU submission driver. It maps the GPU registers
    and submits work to it.

OS diagram
^^^^^^^^^^^

.. code-block:: none

        SW DRIVERS  │  GPU HW
                    │
   ┌────host─────┐  │  ┌───────┐
   │┌───────────┐│  │  │       │
   ││ panthor.ko◄──────►  GPU  │
   │└───────────┘│  │  │       │
   └─────────────┘  │  └───────┘

.. raw:: latex

   \newpage

.. _panthor-architecture-diagram-15.8+:

GPU Architecture 15.8+
----------------------

From 15.8 onwards, the Panthor driver supports the Access Manager (AM)
architecture, enabling hardware-assisted virtualization.

The following section describes the hardware components and software modules
involved in the AM architecture, as well as the differences in the software
stack between single-OS and multi-OS (virtualisation) modes.

HW Components
^^^^^^^^^^^^^^

The Access Manager consists of the following hardware components:

``GPU``
    Underlying GPU HW that performs graphics processing.

``AM_ACCESS_WINDOW`` (Access Window)
    Provides HW register access to the GPU (when it is connected to the
    underlying GPU HW) and HW messaging registers between it and AM_RESOURCE_GROUP.
    The access manager provides multiple AM_ACCESS_WINDOW instances that can
    be mapped in the devicetree for parallel guest execution.

    The AM_ACCESS_WINDOW abstraction allows multiplexing access to the GPU
    hardware between multiple drivers or domains (Host, VMs).

    Only one instance of the Panthor driver will be active at a time, and the
    Access Manager will switch between them as needed.

    Each AM_ACCESS_WINDOW contains the necessary registers for job submission as
    well as a set of messaging registers for requesting and yielding access to
    the GPU.

``AM_PARTITION_CONTROL``
    Controls the assignment of the GPU to AM_ACCESS_WINDOWs. Connecting the GPU
    HW to an AM_ACCESS_WINDOW is known as "opening" an AM_ACCESS_WINDOW, while
    "closing" an AM_ACCESS_WINDOW would be disconnecting it from the GPU HW.

``AM_RESOURCE_GROUP``
    Provides access to HW messages to and from all AM_ACCESS_WINDOWs.

``AM_GOVERNOR``
    Provides control over the GPU's power and performance levels (DVFS, DCS,
    utilization, cooling/thermal device).
    The power control of the GPU is based on HW counter values and operates
    independently of the arbitration process (AM_ACCESS_WINDOW switching).

``AM_SYSTEM``
    Enables configuration of GPU and AM behaviour. Not involved in arbitration
    (AM_ACCESS_WINDOW switching) process.

``AM_ASSIGN``
    Provides control over the assignment of resources to groups and of groups to
    buses. This is only present in automotive GPUs.

.. raw:: latex

   \newpage

SW Components
^^^^^^^^^^^^^^

Software modules are split per HW interfaces and functionality.
While typically, guest modules reside within a virtual machine,
they can also run in the same environment as the host modules.

These are integrator configurable through the Device Tree definitions
and integrator-specific hypervisors.

The Panthor drivers can be used in both single-OS (Host):

    - :ref:`Panthor Single OS architecture <panthor-architecture-diagram-15.8+-single-os>`

and multi-OS (Guest VM) environments:

    - :ref:`Panthor Multi OS architecture <panthor-architecture-diagram-15.8+-multi-os>`

``panthor.ko``
    This is the main Mali GPU submission driver. It maps the GPU registers
    exposed by its AW and uses it to submit work.

    It also uses the HW messaging registers exposed by its AW to communicate
    with the ``arbiter`` (SW entity managing the AW assignment) via the
    ``panthor-arbitration.ko`` driver. It ensures that the GPU is connected
    to its AW when it intends to submit jobs to the GPU and relinquishes its
    GPU access in the event the ``arbiter`` requests that it yield the GPU to
    another AW.

    Device Tree bindings:

        - :ref:`panthor GPU node for Gen5 AM <panthor-device-tree-gen5-am>`

``panthor_system.ko``
    Refer to: :ref:`panthor_system <panthor-system>`.

    In Multi-OS environments, this driver is located on the host or high
    priviledge domain.

``panthor_governor.ko``
    Refer to: :ref:`panthor_governor <panthor-governor>`.

    In Multi-OS environments, this driver is located on the host or high
    priviledge domain.

``panthor_arbitration.ko``
    Refer to: :ref:`panthor_arbitration <panthor-arbitration>`.

    In Multi-OS environments, this driver is located on the host or high
    priviledge domain.

.. raw:: latex

   \newpage

.. _panthor-architecture-diagram-15.8+-single-os:

Single-OS diagram
^^^^^^^^^^^^^^^^^^

.. code-block:: none

                       SW DRIVERS  │  GPU HW
                                   │
  ┌─────────────host────────────┐  │  ┌───ACCESS MANAGER───┐
  │┌───────────────────────────┐│  │  │┌───┐        ┌─────┐│
  ││          panthor.ko       ◄───────►AW#◄────────►     ││
  │└───────────────────────────┘│  │  │└──▲┘        │     ││
  │┌───────────────────────────┐│  │  │   │         │     ││ ┌─────┐
  ││             ...           ││  │  │   │         │     ││ │     │
  │└───────────────────────────┘│  │  │   └─┐       │ MUX ◄──► GPU │
  │┌───────────────────────────┐│  │  │┌───┐│       │     ││ └─────┘
  ││          panthor.ko       ◄───────►AW0◄────────►     ││
  │└───────────────────────────┘│  │  │└──▲┘│       └──▲──┘│
  │┌───panthor_arbitration.ko──┐│  │  │   │ │          │   │
  ││┌───────┐  ┌──────────────┐││  │  │┌──▼─▼─────────┐│   │
  │││arbiter◄──►resource-group◄────────►RESOURCE_GROUP││   │
  ││└───▲───┘  └──────────────┘││  │  │└──────────────┘│   │
  ││    │   ┌─────────────────┐││  │  │┌───────────────┴─┐ │
  ││    └───►partition-control◄────────►PARTITION_CONTROL│ │
  ││        └─────────────────┘││  │  │└─────────────────┘ │
  │└───────────────────────────┘│  │  │                    │
  |        ┌───────────────────┐│  │  │┌───────────┐       │
  │        │panthor_governor.ko◄───────►AM_GOVERNOR│       │
  │        └───────────────────┘│  │  │└───────────┘       │
  │          ┌─────────────────┐│  │  │┌─────────┐         │
  │          │panthor_system.ko◄───────►AM_SYSTEM│         │
  │          └─────────────────┘│  │  │└─────────┘         │
  └─────────────────────────────┘  │  └────────────────────┘

In single-OS mode, the Panthor driver (panthor.ko) runs on the host aside
the arbitration (panthor_arbitration.ko), system (panthor_system.ko),
and governor (panthor_governor.ko) drivers.

Integrators could decide to register one or multiple instances of the Panthor
driver, each instance representing a different Access Window (AW0 to AW15) of
the GPU in the system.

.. raw:: latex

   \newpage

.. _panthor-architecture-diagram-15.8+-multi-os:

Multi-OS diagram
^^^^^^^^^^^^^^^^^

The following diagram provides a brief outline of the virtualization stack with
respect to the hardware (HW) components and software (SW) drivers:

.. code-block:: none

                       SW DRIVERS  │  GPU HW
                                   │
                  ┌────guest#───┐  │  ┌───ACCESS MANAGER───┐
                  │┌───────────┐│  │  │┌───┐        ┌─────┐│
                  ││ panthor.ko◄───────►AW#◄────────►     ││
                  │└───────────┘│  │  │└──▲┘        │     ││
                  └─────────────┘  │  │   │         │     ││ ┌─────┐
                                   │  │   │         │     ││ │     │
                                   │  │   │         │ MUX ◄──► GPU │
                  ┌────guest0───┐  │  │   └─┐       │     ││ │     │
                  │┌───────────┐│  │  │┌───┐│       │     ││ └─────┘
                  ││ panthor.ko◄───────►AW0◄────────►     ││
                  │└───────────┘│  │  │└──▲┘│       │     ││
                  └─────────────┘  │  │   │ │       └──▲──┘│
  ┌─────────────host────────────┐  │  │   │ │          │   │
  │┌───panthor_arbitration.ko──┐│  │  │   │ │          │   │
  ││┌───────┐  ┌──────────────┐││  │  │┌──▼─▼─────────┐│   │
  │││arbiter◄──►resource-group◄────────►RESOURCE_GROUP││   │
  ││└───▲───┘  └──────────────┘││  │  │└──────────────┘│   │
  ││    │   ┌─────────────────┐││  │  │┌───────────────┴─┐ │
  ││    └───►partition-control◄────────►PARTITION_CONTROL│ │
  ││        └─────────────────┘││  │  │└─────────────────┘ │
  │└───────────────────────────┘│  │  │                    │
  |        ┌───────────────────┐│  │  │┌───────────┐       │
  │        │panthor_governor.ko◄───────►AM_GOVERNOR│       │
  │        └───────────────────┘│  │  │└───────────┘       │
  │          ┌─────────────────┐│  │  │┌─────────┐         │
  │          │panthor_system.ko◄───────►AM_SYSTEM│         │
  │          └─────────────────┘│  │  │└─────────┘         │
  └─────────────────────────────┘  │  └────────────────────┘

In multi-OS mode, the Panthor driver (panthor.ko) runs in multiple guests.
Each guest can have one or more AWs assigned to it.

The host runs the arbitration (panthor_arbitration.ko), system (panthor_system.ko),
and governor (panthor_governor.ko) drivers, and is responsible for managing the
AW assignments and ensuring that the guests have access to the GPU hardware as
needed.

It is the responsibility of the hypervisor to manage the scheduling of the guests
and ensure that they have access to the GPU hardware when needed.

.. note::

   The synchronization between the Host and Guests drivers goes both via the
   AW messaging registers (AW switching) and the power management (power-domains,
   runtime PM, vendor specific mechanisms, etc).
   Ref: :ref:`device tree dependencies (15.8+) <panthor-device-tree-dependencies-15.8+>`

Contents
========
.. toctree::
   :maxdepth: 5

   integration/index
   system
   governor
   arbitration
   memory_management
   power_management
   instrumentation/index
   testing/index
   glossary
