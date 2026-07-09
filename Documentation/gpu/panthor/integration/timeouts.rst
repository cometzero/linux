.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

=============================
drm/panthor driver - Timeouts
=============================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. _panthor-timeouts:

Timeouts in panthor can be configured to control the behavior of
Panthor interactions with firmware, power management, scheduling and
hardware operations.

Panthor supports programming timeouts using Kernel configurations,
syfs/debugfs interfaces and module parameters.

Android OS enforces two strict time limits: ANR timeout and SWT.
Timeouts configuring too high can cause applications to block for an extended
period, increasing the risk of hitting ANR Therefore, ensure below timeouts in
Panthor are capped appropriately to remain within ANR time limits.

.. note:: Guidelines for setting timeouts:

   - Refer to the timeout descriptions and section, in the Kconfig.profile file
     and the ABI (sysfs/debugfs) documentation, for details about ANR and SWT
     time limits.
   - During the development phase, you may want to set timeouts to a higher value
     to avoid hitting ANR or SWT.
   - On production device, adjust ANR/SWT sensitive timeouts to satisfy Android OS
     requirement.

For the list of build time configurable timeouts and default values, refer:

.. literalinclude:: ../../../../drivers/gpu/drm/panthor/Kconfig.profile
  :language: kconfig

.. raw:: latex

   \newpage

For the list of sysfs/debugfs configurable timeouts, refer:

* Stable: :ref:`Documentation/ABI/stable/sysfs-driver-panthor-timeouts <abi_file_stable_sysfs_driver_panthor_timeouts>`

.. literalinclude:: ./../../../ABI/stable/sysfs-driver-panthor-timeouts

* Testing: :ref:`Documentation/ABI/testing/debugfs-driver-panthor-timeouts <abi_file_testing_debugfs_driver_panthor_timeouts>`

.. literalinclude:: ./../../../ABI/testing/debugfs-driver-panthor-timeouts
