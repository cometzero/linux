.. SPDX-License-Identifier: GPL-2.0 or MIT

.. raw:: latex

   \newpage

=========================================
 drm/Panthor driver - Memory Management
=========================================

.. :Copyright: (C) 2026 ARM Limited. All rights reserved.

.. _panthor-protected-memory:

Panthor Protected Memory Integration
====================================

Panthor requires the platform to provide a protected DMA HEAP.
This DMA heap must be identifiable via a string name.
The name is defined by the system integrator, it could be hard coded
in the heap driver, defined by a module parameter of the heap driver
or else.

.. code-block:: none

    User
        ┌─────────────────────────────┐
        |           Application       |
        └─────────────▲───────────────┘
            |         |          |
            | DMA-BUF |          | Protected
            |         |          | Job Submission
    --------|---------|----------|---------
    Kernel  |         |          |
            |         |          |
            |         |  DMA-BUF |
    ┌───────▼─────────────┐    ┌─▼───────┐
    | DMA PROTECTED HEAP  |◄───| Panthor |
    | (Vendor specific)   |    |         |
    └─────────────────────┘    └─────────┘
            |                    |
    --------|--------------------|---------
    HW      |                    |
            |                    |
    ┌───────▼───────────────┐  ┌─▼───┐
    | Trusted FW            |  |     |
    | Protected Memory      ◄──► GPU |
    └───────────────────────┘  └─────┘

To configure Panthor to use the protected memory heap, pass the protected memory
heap string name as module parameter of the Panthor module.

Example:

    .. code-block:: shell

        insmod panthor.ko protm_heap_name=“vendor_protected_heap"

If `protm_heap_name` module parameter is not provided, Panthor will not support
protected job execution.

.. raw:: latex

   \newpage

.. _panthor-coherent-memory:

Panthor System Coherency
========================

System coherency in this case means that the GPU can snoop on the CPU's cache to remain coherent
without explicit cache maintenance operations.

If system coherency is enabled when SMMU is configured in non-identity mode, then for functional
correctness Panthor driver will map all buffer objects as cached on the CPU side and
shareable/coherent on the GPU side.

To enable system coherency on Panthor there are two methods depending on the GPU:

GPU Architecture 10.8 to 14.8
-----------------------------

Add `dma-coherent;` to the :ref:`panthor GPU node for Valhall <panthor-device-tree-valhall-csf>`.

Example:
    .. code-block:: none

        gpu: gpu@fb000000 {
            compatible = "arm,mali-valhall-csf";
            ...
            dma-coherent;
        };

.. raw:: latex

   \newpage

GPU Architecture 15.8+
----------------------

1. Add an iommu device tree node for the SMMU onboard the GPU if one does not exist already.
2. Add `dma-coherent` to the :ref:`panthor_system node <panthor-device-tree-gen5-am-system>`.
3. Add `dma-coherent` to the :ref:`panthor GPU node for Gen5 AM <panthor-device-tree-gen5-am>`.
4. Hook the SMMU into the `gpu` nodes.
    - `arm,smmu-v3` mandates `#iommu-cells = <1>`, so each IOMMU specifier carries a distinct
      Stream ID per context.

        - :ref:`Documentation/devicetree/bindings/iommu/arm,smmu-v3.yaml <iommu-cells>`
        - :ref:`Documentation/devicetree/bindings/iommu/arm,smmu.yaml <iommu-cells>`

    - Each `gpu` node needs two distinct Stream IDs for protected and non-protected mode.
    - Stream ID encoding from the Mali architecture specification:

        - BIT[0]: Set for protected mode
        - BIT[1..4]: Access Window index

    Example:

    .. code-block:: none

        {
            smmu_600: iommu@a4800000 {
                #iommu-cells = <1>;
                compatible = "arm,smmu-v3";
                reg = <0x0 0xa4800000 0x0 0x800000>;
                interrupts = <0 95 1>;
                interrupt-names = "combined";
                status = "okay";
                msi-parent = <&gic_its 0x10000>;
                interrupt-parent = <&gic>;
            };
        };

        panthor_system: panthor-system@68000000 {
            compatible = "arm,mali-gen5-am-system";
            reg = <0x68000000 0x10000>;
            reg-names = "system";
            interrupts = <GIC_SPI 168 IRQ_TYPE_LEVEL_HIGH>;
            interrupt-names = "system";
            clocks = <&mali_gpu_clk>;
            clock-names = "gpu";
            dma-coherent;
        };

        &gpu {
            dma-coherent;
            iommus = <&smmu_600 0 &smmu_600 1>;
        };

5. On boot, set the iommu_group for the GPU to identity mode in the shell.

    - This must be done while no drivers are bound to the group.
    - See :ref:`Documentation/ABI/testing/sysfs-kernel-iommu_groups <abi_file_testing_sysfs_kernel_iommu_groups>`

.. raw:: latex

   \newpage

6. Load Panthor driver. Example:

    .. code-block:: bash

        iommu_groups=( /sys/kernel/iommu_groups/* )

        for group in "${iommu_groups[@]}"; do
            devices=( $group/devices/* )

            for dev in "${devices[@]}"; do
                if [[ "$dev" == *".gpu"* ]]; then
                    echo identity > $group/type
                    break
                fi
            done
        done

        modprobe panthor

.. raw:: latex

   \newpage

Panthor 16KB support
====================

The kernel must be compiled with CONFIG_ARM64_16K_PAGES=y
Refer to: ``arch/arm64/Kconfig``

Panthor Hugepages allocation
============================

1. Ensure the system supports 2MB hugepage size:

    .. code-block:: bash

        cat /sys/kernel/mm/transparent_hugepage/hpage_pmd_size
        2097152

2. Configure SHMEM to allow using hugepages:

    .. code-block:: bash

        echo "within_size" > /sys/kernel/mm/transparent_hugepage/shmem_enabled
