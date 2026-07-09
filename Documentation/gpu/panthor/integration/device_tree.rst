.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

================================
drm/Panthor driver - Device Tree
================================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. _panthor-device-tree:

Device Trees
============

Refer to the :ref:`architecture diagram <panthor-architecture-diagram>` for an overview of the Panthor driver
architecture, and the interaction.

.. _panthor-device-tree-10.8-to-14.8:

GPU Architecture 10.8 to 14.8
=============================

.. note::

   * References to GPU Architectures 10.8 to 14.8 are inherited from upstream code
   * Support is provided by mainline Linux kernel only.
   * Arm does not provide official support for GPU Architecture 10.8 to 14.8
     in the Downstream delivery.

.. _panthor-device-tree-valhall-csf:

``panthor.ko``:

* See ``Documentation/devicetree/bindings/gpu/arm,mali-valhall-csf.yaml``

.. literalinclude:: ../../../devicetree/bindings/gpu/arm,mali-valhall-csf.yaml

.. raw:: latex

   \newpage

.. _panthor-device-tree-15.8+:

GPU Architecture 15.8+
======================

.. _panthor-device-tree-gen5-am-system:

``panthor-system.ko``:

* See ``Documentation/devicetree/bindings/gpu/arm,mali-gen5-am-system.yaml``

.. literalinclude:: ../../../devicetree/bindings/gpu/arm,mali-gen5-am-system.yaml

.. raw:: latex

   \newpage

.. _panthor-device-tree-governor:

``panthor-governor.ko``:

* See ``Documentation/devicetree/bindings/gpu/arm,mali-gpu-governor.yaml``

.. literalinclude:: ../../../devicetree/bindings/gpu/arm,mali-gpu-governor.yaml

.. raw:: latex

   \newpage

.. _panthor-device-tree-gen5-am-arbitration:

``panthor-arbitration.ko``:

* See ``Documentation/devicetree/bindings/gpu/arm,mali-gen5-am-arbitration.yaml``

.. literalinclude:: ../../../devicetree/bindings/gpu/arm,mali-gen5-am-arbitration.yaml

.. raw:: latex

   \newpage

.. _panthor-device-tree-gen5-am:

``panthor.ko``:

* See ``Documentation/devicetree/bindings/gpu/arm,mali-gen5-am.yaml``

.. literalinclude:: ../../../devicetree/bindings/gpu/arm,mali-gen5-am.yaml

.. raw:: latex

   \newpage

.. _panthor-device-tree-dependencies-15.8+:

Module dependencies (insmod ordering: Single-OS and Multi-OS)
--------------------------------------------------------------

The device node dependencies can be defined using different mechanisms, such as:

* Device links (Single-OS or modules withing the same domain)
* Generic power domains (Single-OS or Multi-OS)
* Vendor specific mechanisms. Such mechanism is not covered by the Panthor
  documentation. The support for Single-OS or Multi-OS is dependent on the
  vendor implementation.

It is an essential requirement to define the dependencies between the nodes,
to ensure the correct probe ordering and avoid integration issues, such as:

* Invalid access to the GPU registers while GPU is powered off.
* Broken runtime PM flow
* Inability to resume the GPU after runtime suspend

.. raw:: latex

   \newpage

.. _panthor-device-tree-device-links:

Device links (Single-OS)
^^^^^^^^^^^^^^^^^^^^^^^^^

.. note::

    The mechanism is only supported for Single-OS systems, where
    all the modules are within the same domain and can communicate
    via the Linux kernel device link API.

Refer to the Linux kernel :ref:`device link <device_link>` documentation.

The Linux API only allows for a single supplier endpoint per node.
But, Panthor driver supports an extended version of the device link mechanism,
allowing for multiple supplier endpoints per node.

Multi-supplier endpoints API:

.. note::

    .. kernel-doc:: drivers/gpu/drm/panthor/include/panthor_utils.h

.. raw:: latex

   \newpage

Dependencies Example - Single-OS
"""""""""""""""""""""""""""""""""

Example of DTB binding hierarchy for single OS using device links with
multiple suppliers:

.. _panthor-device-tree-driver-ordering:

* gpu_system (``panthor_system.ko``)
   * gpu_governor (``panthor_governor.ko``)
      * gpu_gov_cg (``panthor_governor.ko``)
      * gpu_gov_sc (``panthor_governor.ko``)
      * panthor_arbitration (``panthor_arbitration.ko``)
         * aw0 (``panthor.ko``)
         * aw2 (``panthor.ko``)
         * etc

.. code-block:: none

	gpu_system: panthor-system@XXXXXXXX {
		compatible = "arm,mali-gen5-am-system";
		reg = <0x0 0x68000000 0x0 0x10000>;
		interrupts = <GIC_SPI 168 IRQ_TYPE_LEVEL_HIGH>;
		interrupt-names = "IRQSYS";
		clocks = <&gpu_clock>;
		clock-names = "gpu";
		gpu-supply = <&gpu_supply>;

		...
	};

	gpu_gov: panthor-governor@XXXXXXXX {
		compatible = "arm,mali-gpu-governor", "simple-bus";
		reg = <0x0 0xXXXXXXXX 0x0 0x10000>;
		clocks = <&gpu_clock>;
		clock-names = "gpu";
		gpu-supply = <&gpu_supply>;

		...

		deps {
			suppliers {
				supplier@0 {
					remote = <&gpu_system>;
				};
			};
		};

		gpu_gov_cg: gpu-gov-cg {
			compatible = "arm,mali-gpu-governor", "simple-bus";
			clocks = <&gpu_coregroup_clk>;
			clock-names = "cg";

			...

			deps {
				suppliers {
					supplier@0 {
						remote = <&gpu_system>;
					};
					supplier@1 {
						remote = <&gpu_gov>;
					};
				};
			};

			gpu_gov_sc: gpu-gov-sc {
				compatible = "arm,mali-gpu-governor", "simple-bus";
				clocks = <&gpu_shadercore_clk>;
				clock-names = "sc";

				...

				deps {
					suppliers {
						supplier@0 {
							remote = <&gpu_system>;
						};
						supplier@1 {
							remote = <&gpu_gov_cg>;
						};
					};
				};
			};
		};
	};

	panthor_arbitration: panthor-arbitration@XXXXXXXX {
		compatible = "arm,mali-gen5-am-arbitration";
		reg = <0x0 0xXXXXXXXX 0x0 0x10000>,
		      <0x0 0xXXXXXXXX 0x0 0x10000>;
		reg-names = "pc0", "rg0";
		interrupts = <GIC_SPI 168 IRQ_TYPE_LEVEL_HIGH>,
					 <GIC_SPI 168 IRQ_TYPE_LEVEL_HIGH>;
		interrupt-names = "pc0", "rg0";

		...

		deps {
			suppliers {
				supplier@0 {
					remote = <&gpu_gov>;
				};
			};
		};
	};


	aw0: gpu@XXXXXXXX {
		compatible = "arm,mali-gen5-am";
		reg = <0x0 0xXXXXXXXX 0x0 0x480000>;
		clocks = <&gpu_clock>;
		mali-supply = <&gpu_supply>;
		interrupts = <GIC_SPI 168 IRQ_TYPE_LEVEL_HIGH>;
		interrupt-names = "IRQAW";

		...

		deps {
			status = "disabled";
			suppliers {
				supplier@0 {
					remote = <&panthor_arbitration>;
				};
			};
		};
	};

	aw2: gpu@XXXXXXXX {
		compatible = "arm,mali-gen5-am";
		reg = <0x0 0xXXXXXXXX 0x0 0x480000>;
		clocks = <&gpu_clock>;
		mali-supply = <&gpu_supply>;
		interrupts = <GIC_SPI 168 IRQ_TYPE_LEVEL_HIGH>;
		interrupt-names = "IRQAW";

		...

		deps {
			status = "disabled";
			suppliers {
				supplier@0 {
					remote = <&panthor_arbitration>;
				};
			};
		};
	};

.. raw:: latex

   \newpage

.. panthor-device-tree-generic-power-domains:

Generic power domains
^^^^^^^^^^^^^^^^^^^^^

.. note::

    The mechanism is supported for both Single-OS and Multi-OS systems, but
    requires the use of a vendor specific implementation to define the
    dependencies across domains.

Generic power domain can be used to define the dependencies between the nodes,
the `power-domains` property can be used to bind against a power domain
provider.

Integrators must define the hierarchy in their implementation of the vendor
power domain. It could be a pure Linux kernel driver or backed by a protocol
such as SCMI.

Dependencies Example - Single or Multi-OS
"""""""""""""""""""""""""""""""""""""""""

For a multi-OS system, the same hierarchy can be used, but with the nodes
shared across the different OSes, and the cross-domain dependencies defined
via vendor specific mechanisms.

Example of DTB binding hierarchy for multi-OS:

* Host
   * gpu_system (``panthor_system.ko``)
      * gpu_governor (``panthor_governor.ko``)
         * gpu_gov_cg (``panthor_governor.ko``)
         * gpu_gov_sc (``panthor_governor.ko``)
         * panthor_arbitration (``panthor_arbitration.ko``)
* Guest0
   * aw0 (``panthor.ko``: cross-domain dependency to panthor_arbitration)
* Guest1
   * aw2 (``panthor.ko``: cross-domain dependency to panthor_arbitration)
* etc

Example of DTB binding using an SCMI Virtio power domain provider:

.. code-block:: none

	firmware {
		scmi {
			compatible = "arm,scmi-virtio";
			#address-cells = <1>;
			#size-cells = <0>;
			scmi_pd: protocol@11 {
				reg = <0x11>;
				#power-domain-cells = <1>;
			};
		};
	};

	gpu_system: panthor-system@XXXXXXXX {
		compatible = "arm,mali-gen5-am-system";
		reg = <0x0 0x68000000 0x0 0x10000>;
		clocks = <&gpu_clock>;
		clock-names = "gpu";

		...

		power-domains = <&scmi_pd 0>;
	};

	gpu_gov: panthor-governor@XXXXXXXX {
		compatible = "arm,mali-gpu-governor", "simple-bus";
		reg = <0x0 0xXXXXXXXX 0x0 0x10000>;
		clocks = <&gpu_clock>;
		clock-names = "gpu";

		...

		power-domains = <&scmi_pd 1>;


		gpu_gov_cg: gpu-gov-cg {
			compatible = "arm,mali-gpu-governor", "simple-bus";
			clocks = <&gpu_coregroup_clk>;
			clock-names = "cg";

			...

			power-domains = <&scmi_pd 2>;

			gpu_gov_sc: gpu-gov-sc {
				compatible = "arm,mali-gpu-governor", "simple-bus";
				clocks = <&gpu_shadercore_clk>;
				clock-names = "sc";

				...

				power-domains = <&scmi_pd 3>;
			};
		};

	};

	panthor_arbitration: panthor-arbitration@XXXXXXXX {
		compatible = "arm,mali-gen5-am-arbitration";
		reg = <0x0 0xXXXXXXXX 0x0 0x10000>,
		      <0x0 0xXXXXXXXX 0x0 0x10000>;
		reg-names = "pc0", "rg0";

		...

		power-domains = <&scmi_pd 4>;
	};

	aw0: gpu@XXXXXXXX {
		compatible = "arm,mali-gen5-am";
		reg = <0x0 0xXXXXXXXX 0x0 0x480000>;
		clocks = <&gpu_clock>;

		...

		power-domains = <&scmi_pd 5>;
	};

	aw2: gpu@XXXXXXXX {
		compatible = "arm,mali-gen5-am";
		reg = <0x0 0xXXXXXXXX 0x0 0x480000>;
		clocks = <&gpu_clock>;

		...

		power-domains = <&scmi_pd 6>;
	};

Generic power domains Linux Documentation
"""""""""""""""""""""""""""""""""""""""""""

* See ``Documentation/devicetree/bindings/power/power-domain.yaml``

.. raw:: latex

   \newpage

Tips and Tricks
^^^^^^^^^^^^^^^

If ever you are facing power management or probe ordering issues during
the integration phase. Here are some tips and tricks to help:

* Use a fake fixed clock and regulator. It helps rule out HW power management
  issues guarantiying the Kernel drivers are not messing with the HW power state.
  In some cases, you will need to guaranty the GPU HW is powered up before
  insmodding the driver.

  * Fixed clock DTB binding:

    * See ``Documentation/devicetree/bindings/clock/fixed-clock.yaml``

  * Fixed regulator DTB binding:

    * See ``Documentation/devicetree/bindings/regulator/fixed-regulator.yaml``

* Use device links described :ref:`here <panthor-device-tree-device-links>`.
  The use of power-domains or vendor specific mechanisms could make the
  debugging process harder.

* If device links are too complex, start by insmodding one driver at a time by
  respecting the order defined :ref:`here <panthor-device-tree-driver-ordering>`.
