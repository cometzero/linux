.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

========================================
 drm/Panthor driver - Power Management
========================================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. _panthor-always_on:

Panthor DRM always_on implementation
====================================

.. note::

    The feature is only available for GPU Architecture 15.8+.

Users can select the always_on by writing into the Runtime PM sysfs node.

To select:

.. code-block:: shell

    echo "on" > /sys/bus/platform/devices/[a-f0-9]*.gpu/power/control

To deselect:

.. code-block:: shell

    echo "auto" > /sys/bus/platform/devices/[a-f0-9]*.gpu/power/control

If `always_on` is selected all present power domains (shader, tiler and neural
accelerator), external power and clock will be kept on.

.. note::

    - Single AW:

        Panthor always_on implementation will guaranty the control of the GPU
        power domains (L2, Shader Cores, Neural Accelerator, RTU) is done by
        the host instead of the FW. And, since there is only one AW, the GPU
        will remain always powered on.

    - Multi AWs:

        If you are using more than one AW on your system, an other level of
        always_on is available from panthor_system. It prevents turning
        off the clk and regulator of the GPU.

        In such scenario, the AW can still go idle. Meaning panthor can loose
        access to the GPU.

        The Panthor always_on implementation will, in such scenario, guaranty the
        control of the GPU power domains (L2, Shader Cores, Neural Accelerator,
        RTU) is done by the host instead of the FW.

        Ref: :ref:`Panthor system always_on implementation <panthor-system-always-on>`

For more details on the list of runtime PM sysfs interfaces, refer to:

- :ref:`Documentation/ABI/testing/sysfs-devices-power <abi_file_testing_sysfs_devices_power>`

Panthor core_mask debugfs interface
===================================

Shader and/or neural core mask can be adjusted via debugfs entry:

.. code-block:: bash

    echo <core_mask> > /sys/kernel/debug/dri/[0-9]*/core_mask

For more details on the `core_mask` debugfs interfaces, refer to:

- :ref:`Documentation/ABI/testing/debugfs-driver-panthor <abi_file_testing_debugfs_driver_panthor>`
