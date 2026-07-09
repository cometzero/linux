.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

===============================
drm/Panthor driver - Interfaces
===============================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. _panthor-interfaces:

Panthor interfaces: Sysfs/Debugfs/module_params/etc
===================================================

Refer to the following documentations for the definitions of
Panthor interfaces:

- Stable:
    - :ref:`Documentation/ABI/stable/sysfs-driver-panthor <abi_file_stable_sysfs_driver_panthor>`

.. literalinclude:: ./../../../ABI/stable/sysfs-driver-panthor

.. raw:: latex

   \newpage

- Testing:
    - :ref:`Documentation/ABI/testing/debugfs-driver-panthor <abi_file_testing_debugfs_driver_panthor>`

.. literalinclude:: ./../../../ABI/testing/debugfs-driver-panthor

.. raw:: latex

   \newpage

- Profiling:
    - :ref:`Documentation/ABI/testing/sysfs-driver-panthor-profiling <abi_file_testing_sysfs_driver_panthor_profiling>`

.. literalinclude:: ./../../../ABI/testing/sysfs-driver-panthor-profiling

Certain features, like enabling the FW log and the name of
the protected heap, can be configured via module parameters.

An up-to-date list of these can be obtained using tools
like `modinfo`.
