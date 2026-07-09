.. SPDX-License-Identifier: GPL-2.0 or MIT
.. include:: <isonum.txt>

.. raw:: latex

   \newpage

=============================
 drm/Panthor/Governor driver
=============================

.. :Copyright: (C) 2024 ARM Limited. All rights reserved.

.. _panthor-governor:

Introduction
============

The Panthor Governor implements support for the DevFreq framework and power
usage calculations using Arm's Intelligent Power Allocation (IPA) thermal
control solution.

It migrates support for dynamic voltage-frequency scaling (DVFS),
and Dynamic Core Scaling (DCS), as well as the previously mentioned solutions,
to a new standalone module.

The Panthor Governor is a reference driver, and can be customized to meet an
integrator's specific system requirements. It can operate in 2 modes:

- DEVFREQ_GOV_SIMPLE_ONDEMAND: Reports DevFreq status and controls
                               clock, supply, core mask of the top
                               level domain.
- DEVFREQ_GOV_PASSIVE: Controls clock and supply of a sub-domain
                       based on its parent devfreq device.

.. raw:: latex

   \newpage

Architecture
============

The top-level architecture of the governor looks like the following:


.. code-block:: none

   ┌───────────────────────────────────────────────────────────────────────────┐
   │                           Panthor Governor                                │
   │                                                                           │
   │   ┌───────────────────────────────────────────────────────────────────┐   │
   │   │                        Main DevFreq loop                          │   │
   │   └─────────▲─────────────────────────▲───────────────────────────────┘   │
   │             |                         |                                   │
   │             │                         │                                   │
   │   ┌─────────+─────────┐   ┌───────────+───────────┐   ┌───────────────┐   │
   │   │                   │   │                       │   │               │   │
   │   │ Core mask control │   │   IPA_CONTROL and     ◄───► Cooling device│   │
   │   │                   │   │   utilization         |   | and IPA power │   │
   │   │                   │   │                       │   │ models        │   │
   │   └───────────────────┘   └───────────────────────┘   └───────────────┘   │
   │                                                                           │
   └───────────────────────────────────────────────────────────────────────────┘

The driver core takes of starting the main DevFreq loop.

Each of the other functional blocks are designed as *clients*, each capable of
supporting multiple driver probes.

The clients communicate with the top-level governor via a well-defined interface,
presented as a structure containing optional callbacks.

When setting these callbacks to null, the default implementation of the
appropriate client is used.

It is also possible to override these function pointers to integrate into the
driver's main loop.

Each of the subsystems follow the same general API pattern:

 1. ``panthor_governor_<subsystem>_init`` takes the client functions to create
    an instance of the client.
 2. ``panthor_governor_<subsystem>_register`` initializes and activates the
    client.
 3. ``panthor_governor_<subsystem>_unregister`` halts the execution of the
    subsystem but leaves the resources intact.
 4. ``panthor_governor_<subsystem>_term`` releases the resources held by the
    subsystem.

The following files contain the client definitions and function pointers for the
core mask control and IPA interface, respectively:

 - ``drivers/gpu/drm/panthor/governor/panthor_governor_core_mask.h``
 - ``drivers/gpu/drm/panthor/governor/panthor_governor_ipa.h``

The IPA power models are not exposed as a separate interface because they
do not integrate with the DevFreq loop directly. Instead, it obtains
utilization information and GPU performance counters from the IPA_CONTROL
interface, and then uses one of several models to estimate power consumption.

One of the core design principles of the driver is to have graceful fallbacks
for missing functional blocks.

For instance, if the underlying hardware does not support either core mask
control or the IPA_CONTROL interface, neither of these subsystems are registered.

It is also possible to opt out of using these interfaces by not specifying the
respective information in the device tree.

Limitations
============

Core mask control and IPA power model are not supported for GPU
which has multiple partitions supported by single set of clock/regulator.

.. raw:: latex

   \newpage

Utilization
===========

Calculating device utilization is based on the GPU_ACTIVE_CYCLES performance
counter.

If multiple partitions are supported, counters of all partitions will be
accounted for.

It is assumed that this counter is driven by the top-level clock, which is used
to convert the cycles back to active time. Due to the dependency on the clock,
utilization can only be collected while operating at a single performance point,
and reset when the opp is changed.

.. note::
    The current governor-specific hardware interface does not provide information
    about when the GPU entered protected mode or when a GPU reset was issued,
    only a boolean indicator of the event.

    Due to the lack of synchronization around these events, the GPU_ACTIVE_CYCLES
    may be non-monotonically increasing over the DevFreq sampling period.

    In the case of such samples, we supply DevFreq with the appropriate error
    code and discard that sampling period's worth of data.

For overriding the default IPA client implementation, the following client
functions should be changed:

.. code-block:: c

   struct panthor_governor_ipa_client_funcs {
        int (*get_status)(struct panthor_governor_ipa_client *client,
                struct devfreq_dev_status *status);
        int (*update)(struct panthor_governor_ipa_client *client);
        int (*private_data_init)(struct panthor_governor_ipa_client *client,
                    unsigned long current_frequency);
        void (*private_data_term)(struct panthor_governor_ipa_client *client);
    };

The two functions invoked by DevFreq are ``get_status`` and ``update`` which
directly feed into the main loop, and are then used to signal changes to the
underlying frequency, respectively. Internal state tracking and implementation
can be overwritten using the ``private_data_init`` and ``private_data_term``
functions, which get called during device initialization.

For more information about the DevFreq sysfs entries, please consult:

- :ref:`Documentation/ABI/testing/sysfs-class-devfreq <abi_file_testing_sysfs_class_devfreq>`

.. raw:: latex

   \newpage

Core masks
==========

The Panthor Governor hardware interface allows for recommending a core mask to
the MCU via the GOV_CORE_MASK register if this functionality is supported.

.. note::
    The mask will be taken into account only when shader core control is delegated
    to the MCU. Care must be taken to ensure that the recommended core mask
    does not end up with disjoint sets of cores against present cores in the GPU.

When overriding the core mask client, the client functions table contains two
functions:

.. code-block:: c

    struct panthor_governor_core_mask_client_funcs {
        int (*update)(struct panthor_governor_core_mask_client *client, u64 target_core_mask);
        u64 (*get)(struct panthor_governor_core_mask_client *client);
    };

The ``update`` function is used to write a new suggested core mask to the
GOV_CORE_MASK register when transitioning to a new opp, and the ``get`` function
is used to obtain the current core mask.

Core mask opp changes can happen at a fixed frequency from DevFreq status query,
based on the utilization of the GPU.

In addition, the core mask gets updated on DevFreq target update to make sure the
DVFS new opp and core mask opp are in sync.

The current core mask is available as an extension under the Governor's devfreq
sysfs node. See :ref:`Panthor Governor Interfaces <panthor-governor-interfaces>`
for more details.

.. raw:: latex

   \newpage

Power model
===========

To supply the kernel's IPA PID with the appropriate values, the power model
subsystem uses the IPA model to provide the estimated real power usage for
thermal management framework.

For example, governor can be registered for kernel energy model and cooperate
with it for energy-aware decision.

**IPA model**:
    the IPA model uses a series of GPU performance counters and corresponding
    weights to calculate the output of a linear model estimating the power
    utilization over a given period. The performance counter blocks, the offsets
    or indices of the counters in the blocks and the weights must be specified
    in the devicetree.

If cycle counter is not less than the ``threshold-cycles`` the power model
subsystem will estimate the power usage. Otherwise the power usage won't be
estimated by governor.

The devicetree node (``ipa-model``) is optional, but once specified, requires
all of the entries and a domain regulator to be provided in order to function.

This interface does not provide a top-level interface, because it does not
interact with the DevFreq loop, rather integrating with the IPA control and
utilization interface in order to obtain counters.

The parametrization of the model depends heavily on the hardware being used and
should be unique to every platform. In case of doubt when doing the integration,
please contact Arm for support.

For more information about the devicetree bindings, please see the schema and
documentation provided in `panthor_governor node <panthor-device-tree-governor>`.

.. raw:: latex

   \newpage

.. _panthor-governor-interfaces:

Interfaces
==========

- Stable:

    - :ref:`Documentation/ABI/stable/sysfs-driver-panthor-governor <abi_file_stable_sysfs_driver_panthor_governor>`

.. literalinclude:: ./../../ABI/stable/sysfs-driver-panthor-governor
