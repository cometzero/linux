.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

.. _panthor-testing:

=======================================
 drm/Panthor driver - Testing
=======================================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. _panthor-testing-aw-switching:

Testing AW Switching
=====================

The following sequence outlines the process for artificially simulating AW
switching for a specific `panthor.ko` instance (e.g. ``panthor@68100000``)
using runtime PM sysfs interface.

It involves the following steps.

1. Identify the panthor gpu instance, example:

    - ``panthor@68100000``

2. Note the runtime PM sysfs path, example:

    - ``/sys/devices/platform/68100000.gpu/power/``

3. Configure auto-suspend delay to 0, example

.. code-block:: bash

   echo 0 > /sys/devices/platform/68100000.gpu/power/autosuspend_delay_ms

4. Set the runtime PM control to "on" to ensure the AW is "opened" and the GPU
   is connected to it.

.. code-block:: bash

   echo "on" > /sys/devices/platform/68100000.gpu/power/control

5. This step is optional, where you can wait for a predefined amount of time.

6. Set the runtime PM control to "auto".

.. code-block:: bash

   echo "auto" > /sys/devices/platform/68100000.gpu/power/control

7. Wait for panthor instance to suspend.

.. code-block:: bash

   cat /sys/devices/platform/68100000.gpu/power/runtime_status

8. Repeat steps 4-7 to simulate AW switching.

.. raw:: latex

   \newpage

.. hint::

    .. raw:: latex

       \scriptsize

    **Example script:**

    .. code-block:: bash

        $ cat ./aw_switch.sh

        #!/usr/bin/sh
            AW_INSTANCE=""
            DELAY=0
            if [ "$#" -ne 2 ]; then
                echo "Usage: $0 <panthor-instance> <delay>"
                echo "Example: $0 68100000.gpu .01"
                exit 1
            fi

            AW_INSTANCE=${1}
            DELAY=${2}
            SYSFS_POWER_PATH=/sys/bus/platform/devices/${AW_INSTANCE}/power

            if [ ! -d "${SYSFS_POWER_PATH}" ]; then
                echo "Error: AW instance ${AW_INSTANCE} not found."
                exit 1
            fi

            echo -n "Starting dummy GPU load on ${AW_INSTANCE} with delay ${DELAY}s... "
            while true; do
                echo "on" >"${SYSFS_POWER_PATH}/control"
                sleep "${DELAY}"
                echo "auto" >"${SYSFS_POWER_PATH}/control"
                # read runtime_status to check if the device is suspended
                while [ "$(cat "${SYSFS_POWER_PATH}/runtime_status")" != "suspended" ]; do
                    :
                done
            done

    .. raw:: latex

       \normalsize

    Multiple instances of the above script can be run to trigger AW switching on
    different ``panthor`` instances. For example:

    .. code-block:: bash

        ./aw_switch.sh 68100000.gpu 0.01 &
        ./aw_switch.sh 68580000.gpu 0.01 &

.. raw:: latex

   \newpage
