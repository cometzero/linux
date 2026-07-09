/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2023 Collabora ltd. */

#ifndef __PANTHOR_FW_COMMON_H__
#define __PANTHOR_FW_COMMON_H__

#include "panthor_device.h"

struct workqueue_struct;

/**
 * enum panthor_fw_binary_entry_type - Firmware binary entry type
 */
enum panthor_fw_binary_entry_type {
	/** @CSF_FW_BINARY_ENTRY_TYPE_IFACE: Host <-> FW interface. */
	CSF_FW_BINARY_ENTRY_TYPE_IFACE = 0,

	/** @CSF_FW_BINARY_ENTRY_TYPE_CONFIG: FW config. */
	CSF_FW_BINARY_ENTRY_TYPE_CONFIG = 1,

	/** @CSF_FW_BINARY_ENTRY_TYPE_FUTF_TEST: Unit-tests. */
	CSF_FW_BINARY_ENTRY_TYPE_FUTF_TEST = 2,

	/** @CSF_FW_BINARY_ENTRY_TYPE_DATA_BUFFER: Log buffer interface. */
	CSF_FW_BINARY_ENTRY_TYPE_DATA_BUFFER = 3,

	/** @CSF_FW_BINARY_ENTRY_TYPE_TIMELINE_METADATA: Timeline metadata interface. */
	CSF_FW_BINARY_ENTRY_TYPE_TIMELINE_METADATA = 4,

	/**
	 * @CSF_FW_BINARY_ENTRY_TYPE_BUILD_INFO_METADATA: Metadata about how
	 * the FW binary was built.
	 */
	CSF_FW_BINARY_ENTRY_TYPE_BUILD_INFO_METADATA = 6,

	/** @CSF_FW_BINARY_ENTRY_TYPE_FUNC_CALL_LIST: Function call patch list. */
	CSF_FW_BINARY_ENTRY_TYPE_FUNC_CALL_LIST = 7,

	/** @CSF_FW_BINARY_ENTRY_TYPE_PAGE_FAULT_COUNT: FW page fault counter location */
	CSF_FW_BINARY_ENTRY_TYPE_PAGE_FAULT_COUNT = 8,
};

#define CSF_FW_BINARY_ENTRY_TYPE(ehdr)					((ehdr) & 0xff)
#define CSF_FW_BINARY_ENTRY_SIZE(ehdr)					(((ehdr) >> 8) & 0xff)
#define CSF_FW_BINARY_ENTRY_UPDATE					BIT(30)
#define CSF_FW_BINARY_ENTRY_OPTIONAL					BIT(31)

#define CSF_FW_BINARY_IFACE_ENTRY_RD					BIT(0)
#define CSF_FW_BINARY_IFACE_ENTRY_WR					BIT(1)
#define CSF_FW_BINARY_IFACE_ENTRY_EX					BIT(2)
#define CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_NONE			(0 << 3)
#define CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_CACHED			(1 << 3)
#define CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_UNCACHED_COHERENT		(2 << 3)
#define CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_CACHED_COHERENT		(3 << 3)
#define CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_MASK			GENMASK(4, 3)
#define CSF_FW_BINARY_IFACE_ENTRY_PROT					BIT(5)
#define CSF_FW_BINARY_IFACE_ENTRY_DYNAMIC				BIT(28)
#define CSF_FW_BINARY_IFACE_ENTRY_FULLY_BACKED				BIT(29)
#define CSF_FW_BINARY_IFACE_ENTRY_SHARED				BIT(30)
#define CSF_FW_BINARY_IFACE_ENTRY_ZERO					BIT(31)

#define CSF_FW_BINARY_IFACE_ENTRY_SUPPORTED_FLAGS			\
	(CSF_FW_BINARY_IFACE_ENTRY_RD |					\
	 CSF_FW_BINARY_IFACE_ENTRY_WR |					\
	 CSF_FW_BINARY_IFACE_ENTRY_EX |					\
	 CSF_FW_BINARY_IFACE_ENTRY_CACHE_MODE_MASK |			\
	 CSF_FW_BINARY_IFACE_ENTRY_PROT |				\
	 CSF_FW_BINARY_IFACE_ENTRY_SHARED  |				\
	 CSF_FW_BINARY_IFACE_ENTRY_ZERO)

#define CSF_FW_BINARY_IFACE_ENTRY_SUPPORTED_FLAGS_FW_SCHED		\
	(CSF_FW_BINARY_IFACE_ENTRY_SUPPORTED_FLAGS |			\
	 CSF_FW_BINARY_IFACE_ENTRY_DYNAMIC |				\
	 CSF_FW_BINARY_IFACE_ENTRY_FULLY_BACKED)


/**
 * struct panthor_fw_binary_section_entry_hdr - Describes a section of FW binary
 */
struct panthor_fw_binary_section_entry_hdr {
	/** @flags: Section flags. */
	u32 flags;

	/** @va: MCU virtual range to map this binary section to. */
	struct {
		u32 start;
		u32 end;
	} va;

	/** @data: Data to initialize the FW section with. */
	struct {
		u32 start;
		u32 end;
	} data;
};

/**
 * struct panthor_fw_data_buffer_entry_hdr - Describes a data buffer entry
 */
struct panthor_fw_data_buffer_entry_hdr {
	/** @type: Data buffer type */
	u32 type;
	/** @size_address: The address where the MCU shall read the size of the data buffer. */
	u32 size_address;
	/**
	 * @insert_address: The address that shall be dereferenced by the MCU to write
	 * the Insert offset.
	 */
	u32 insert_address;
	/**
	 * @extract_address: The address that shall be dereferenced by the MCU
	 * to read the Extract offset.
	 */
	u32 extract_address;
	/**
	 * @data_address: The address that shall be dereferenced by the MCU
	 * to write the data Buffer.
	 */
	u32 data_address;
	/**
	 * @trace_enable_address: The address where the MCU shall read the array of
	 * Trace Enable bits describing which trace points and features shall be enabled.
	 */
	u32 trace_enable_address;
	/** @trace_enable_entry_count: The number of enable bits this data buffer has. */
	u32 trace_enable_entry_count;
};

/**
 * struct panthor_fw_timeline_metadata_entry_hdr - Describes a timeline metadata entry
 */
struct panthor_fw_timeline_metadata_entry_hdr {
	/** @start_offset: The offset into the FW binary where the timeline metadata starts. */
	u32 start_offset;
	/** @size: The size of the timeline metadata entry. */
	u32 size;
};

/**
 * struct panthor_fw_func_call_list_entry_hdr - Describes a function call list
 */
struct panthor_fw_func_call_list_entry_hdr {
	/** @start_address: Start VA of function patch list in FW memory. */
	u32 start_address;
	/** @end_address: End VA of function patch list in FW memory. */
	u32 end_address;
};

/**
 * struct panthor_fw_build_info_hdr - Describes build information.
 */
struct panthor_fw_build_info_hdr {
	/** @meta_start: Offset of the build info data in the FW binary */
	u32 meta_start;
	/** @meta_size: Size of the build info data in the FW binary */
	u32 meta_size;
};

/**
 * struct panthor_fw_cfg_info_hdr - Describes configuration parameters
 */
struct panthor_fw_cfg_info_hdr {
	/** @address: The address in the firmware image of the configuration option. */
	u32 address;
	/** @min: The lowest legal value of the configuration option. */
	u32 min;
	/** @max: The maximum legal value of the configuration option. */
	u32 max;
};

/**
 * struct panthor_fw_binary_iter - Firmware binary iterator
 *
 * Used to parse a firmware binary.
 */
struct panthor_fw_binary_iter {
	/** @data: FW binary data. */
	const void *data;

	/** @size: FW binary size. */
	size_t size;

	/** @offset: Iterator offset. */
	size_t offset;
};

/**
 * struct panthor_fw_section - FW section
 */
struct panthor_fw_section {
	/** @node: Used to keep track of FW sections. */
	struct list_head node;

	/**
	 * @name: Name of the section, as specified in the binary.
	 *
	 * Can be NULL.
	 */
	const char *name;

	/**
	 * @type: Type of the section, as specified in the binary.
	 */
	enum panthor_fw_binary_entry_type type;

	/** @flags: Section flags, as encoded in the FW binary. */
	u32 flags;

	/** @mem: Section memory. */
	struct panthor_kernel_bo *mem;
	/** @data: Pointer to the section private data structure. */
	void *data;
};

/**
 * struct panthor_fw_section_iface - Describes Firmware interface section
 */
struct panthor_fw_section_iface {
	/** @va: MCU virtual range to map this binary section to. */
	struct {
		u32 start;
		u32 end;
		u32 exe_start;
	} va;
	/**
	 * @data: Initial data copied to the FW memory.
	 *
	 * We keep data around so we can reload sections after a reset.
	 */
	struct {
		const void *buf;
		size_t size;
	} data;
};

/**
 * struct  panthor_fw_section_data_buffer - Firmware data buffer
 */
struct panthor_fw_section_data_buffer {
	/** @hdr: Firmware data buffer entry header */
	struct panthor_fw_data_buffer_entry_hdr hdr;
	/** @size_bytes: Size of data buffer in bytes. */
	size_t size_bytes;
	/** @enable_mask: Pointer to the data buffer enable mask. */
	u32 *enable_mask;
	/** @insert_cpu_va: Address of Insert offset */
	u32 *insert_cpu_va;
	/** @extract_cpu_va: Address of Extract offset */
	u32 *extract_cpu_va;
};

/**
 * struct  panthor_fw_section_timeline_metadata - Firmware timeline metadata header
 */
struct panthor_fw_section_timeline_metadata {
	/** @hdr: Firmware timeline metadata entry header */
	struct panthor_fw_timeline_metadata_entry_hdr hdr;
	/** @data: The start of the timeline metadata */
	u8 const *data;
};

/**
 * struct panthor_fw_section_cfg - firmware configuration section
 */
struct panthor_fw_section_cfg {
	/** @hdr: Firmware configuration header */
	struct panthor_fw_cfg_info_hdr hdr;
};

#define CSF_MCU_SHARED_REGION_START		0x04000000ULL
#define CSF_MCU_SHARED_REGION_SIZE		0x04000000ULL

/**
 * struct panthor_fw_iface_ops - Firmware interface operations
 *
 * This structure abstracts the firmware interface operations for
 * different backend implementations (e.g., CSF vs AM). Each function
 * pointer is expected to be initialized at runtime.
 */
struct panthor_fw_iface_ops {
	/**
	 * @get_hdr_size: Function pointer to return the FW image header size.
	 */
	u32  (*get_hdr_size)(void);

	/**
	 * @validate_header: Function pointer to validate FW binary header.
	 */
	int  (*validate_header)(struct panthor_device *ptdev, void *hdr,
			u32 req_size, u32 *fw_size);

	/**
	 * @init_ifaces: Function pointer to Initialize all firmware interfaces (CSG/CS).
	 */
	int  (*init_ifaces)(struct panthor_device *ptdev);

	/**
	 * @free_ifaces: Function pointer to Free all firmware interface resources.
	 */
	void (*free_ifaces)(struct panthor_device *ptdev);

	/**
	 * @init_global_iface: Function pointer to initialize the firmware global interface.
	 */
	void (*init_global_iface)(struct panthor_device *ptdev);

	/**
	 * @toggle_ping_req: Function pointer to send PING_REQ to firmware and wait for response.
	 */
	int  (*toggle_ping_req)(struct panthor_device *ptdev);

	/**
	 * @toggle_fwcfg_update: Function pointer to send FIRMWARE_CONFIG_UPDATE to firmware
	 * and wait for response.
	 */
	int  (*toggle_fwcfg_update)(struct panthor_device *ptdev);

	/**
	 * @set_idle_timer_ns: Function pointer to set the global idle timer in nanoseconds.
	 */
	int  (*set_idle_timer_ns)(struct panthor_device *ptdev, u64 value_ns);

	/**
	 * @pre_reset: Function pointer to firmware pre reset.
	 */
	void (*pre_reset)(struct panthor_device *ptdev, bool on_hang);

	/**
	 * @post_reset: Function pointer to firmware post reset.
	 */
	void (*post_reset)(struct panthor_device *ptdev);


	/**
	 * @mcu_set_active: Function pointer to set MCU to active state.
	 */
	void (*mcu_set_active)(struct panthor_device *ptdev);

	/**
	 * @halt_mcu: Function pointer to halt the MCU.
	 */
	void (*halt_mcu)(struct panthor_device *ptdev);

	/**
	 * @wait_mcu_active: Function pointer to poll until the MCU becomes active.
	 */
	int  (*wait_mcu_active)(struct panthor_device *ptdev);

	/**
	 * @wait_mcu_halted: Function pointer to poll until the MCU halts.
	 */
	int  (*wait_mcu_halted)(struct panthor_device *ptdev);

	/**
	 * @glb_event_is_fatal: Function pointer to check if a firmware event is fatal.
	 */
	bool (*glb_event_is_fatal)(struct panthor_device *ptdev);

	/**
	 * @get_csf_version: Function pointer to return the CSF (Command Stream Frontend) version.
	 */
	u32  (*get_csf_version)(struct panthor_device *ptdev);

	/**
	 * @get_max_csgs: Function pointer to return the maximum number of CSGs.
	 */
	u32  (*get_max_csgs)(struct panthor_device *ptdev);

	/**
	 * @gpu_suspend: Function pointer to suspend the GPU.
	 */
	int (*gpu_suspend)(struct panthor_device *ptdev);

	/**
	 * @get_csg_user_input_alloc_size: Function pointer to return the allocation size
	 * of CSG user input memory.
	 */
	u32 (*get_csg_user_input_alloc_size)(struct panthor_device *ptdev);

	/**
	 * @alloc_ctx_priv_mem: Function pointer to allocate memory for CTX_PRIV block.
	 */
	struct panthor_kernel_bo * (*alloc_ctx_priv_mem)(struct panthor_device *ptdev);

	/**
	 * @alloc_ctx_input_mem:  Function pointer to allocate memory for CTX_INPUT_BLOCK.
	 */
	struct panthor_kernel_bo * (*alloc_ctx_input_mem)(struct panthor_device *ptdev);

	/**
	 * @update_sync_buf_entry_in_ctx_input_iface: Function pointer to update sync buffer.
	 */
	void (*update_sync_buf_entry_in_ctx_input_iface)(
				struct panthor_kernel_bo *ctx_input_kbo, u32 index, u64 val);

	/**
	 * @update_sync_pages_cnt_in_ctx_input_iface: Function pointer to update sync pages count.
	 */
	void (*update_sync_pages_cnt_in_ctx_input_iface)(
				struct panthor_kernel_bo *ctx_input_kbo, u32 count);

};

/**
 * struct panthor_fw - Firmware management
 */
struct panthor_fw {
	/** @vm: MCU VM. */
	struct panthor_vm *vm;

	/** @sections: List of FW sections. */
	struct list_head sections;

	/** @shared_section: The section containing the FW interfaces. */
	struct panthor_fw_section *shared_section;

	/** @iface: FW interfaces. */
	void *iface;

	/** @fwlog: Struct containing members needed fw logging enabling and managing. */
	struct {
		/** @fwlog.root: Root of the FW debugfs directory. */
		struct dentry *root;

		/** @fwlog.data: Logging Data buffer section */
		struct panthor_fw_section *data;

		/** @fwlog.verbosity: Section containing the 'Log verbosity' header. */
		struct panthor_fw_section *verbosity;

		/**
		 * @fwlog.auto_emit_ms: Auto-emit interval in milliseconds. Disables
		 *                      direct logging.
		 */
		u64 auto_emit_ms;

		/** @fwlog.emit_work: Delayed work for auto-emit. */
		struct delayed_work emit_work;

		/** @fwlog.wq: Workqueue for auto-emit work. */
		struct workqueue_struct *wq;
	} fwlog;

	/** @timeline_metadata_section: CSFFW Timeline metadata section */
	struct panthor_fw_section *timeline_metadata_section;

	/** @timeline_section: CSFFW Timeline buffer section */
	struct panthor_fw_section *timeline_section;

	/** @gpu_metrics_section: GPU Metrics buffer section */
	struct panthor_fw_section *gpu_metrics_section;

	/** @data_buf_ptr_kbo: Data buffer insert and extract pointer buffer. */
	struct panthor_kernel_bo *data_buf_ptr_kbo;

	/** @watchdog: Collection of fields relating to the FW watchdog. */
	struct {
		struct delayed_work ping_work;
	} watchdog;

	/**
	 * @req_waitqueue: FW request waitqueue.
	 *
	 * Everytime a request is sent to a command stream group or the global
	 * interface, the caller will first busy wait for the request to be
	 * acknowledged, and then fallback to a sleeping wait.
	 *
	 * This wait queue is here to support the sleeping wait flavor.
	 */
	wait_queue_head_t req_waitqueue;

	/** @booted: True is the FW is booted */
	bool booted;

	/** @hanged: True when FW hangs on a GLB_FATAL */
	bool hanged;

	/**
	 * @fast_reset: True if the post_reset logic can proceed with a fast reset.
	 *
	 * A fast reset is just a reset where the driver doesn't reload the FW sections.
	 *
	 * Any time the firmware is properly suspended, a fast reset can take place.
	 * On the other hand, if the halt operation failed, the driver will reload
	 * all sections to make sure we start from a fresh state.
	 */
	bool fast_reset;

	/** @irq: Job irq data. */
	struct panthor_irq irq;
	/** @func_call_list: Function call list entry header */
	struct panthor_fw_func_call_list_entry_hdr func_call_list;

	/**
	 * @dummy_csg_priv_kbo: Kernel BO for the dummy page needed to completely back the
	 * CSG_PRIV memory region.
	 */
	struct panthor_kernel_bo *dummy_csg_priv_kbo;

	/** @glb_user_output_block_kbo: Kernel BO for the global user output block register page. */
	struct panthor_kernel_bo *glb_user_output_block_kbo;

	/** @glb_user_output_block_page: Pointer to the global user output block register page. */
	struct page *glb_user_output_block_page;

	/**
	 * @glb_user_output_block_addr: Kernel CPU address mapping of the global user output
	 *  register page.
	 */
	void *glb_user_output_block_addr;

	/** @iface_ops: Fops to firmware interface functions */
	const struct panthor_fw_iface_ops *iface_ops;
};

#ifdef CONFIG_DRM_PANTHOR_FW_REQ_TIMEOUT
#define FW_REQ_TIMEOUT_MS			CONFIG_DRM_PANTHOR_FW_REQ_TIMEOUT
#else
#define FW_REQ_TIMEOUT_MS			250
#endif
#ifdef CONFIG_DRM_PANTHOR_PING_TIMEOUT_MS
#define PING_TIMEOUT_MS				CONFIG_DRM_PANTHOR_PING_TIMEOUT_MS
#else
#define PING_TIMEOUT_MS				250
#endif
#ifdef CONFIG_DRM_PANTHOR_PROGRESS_TIMEOUT_KCYCLES
#define PROGRESS_TIMEOUT_KCYCLES		CONFIG_DRM_PANTHOR_PROGRESS_TIMEOUT_KCYCLES
#else
#define PROGRESS_TIMEOUT_KCYCLES		(5ull * 500 * 1024) /* in units of 1024 cycles */
#endif
#ifdef CONFIG_DRM_PANTHOR_IDLE_HYSTERESIS_NS
#define IDLE_HYSTERESIS_NS			CONFIG_DRM_PANTHOR_IDLE_HYSTERESIS_NS
#else
#define IDLE_HYSTERESIS_NS			10000000
#endif
#ifdef CONFIG_DRM_PANTHOR_IDLE_HYSTERESIS_WITH_SOI_NS
#define IDLE_HYSTERESIS_WITH_SOI_NS		CONFIG_DRM_PANTHOR_IDLE_HYSTERESIS_WITH_SOI_NS
#else
#define IDLE_HYSTERESIS_WITH_SOI_NS		2000000
#endif
#ifdef CONFIG_DRM_PANTHOR_PWROFF_HYSTERESIS_US
#define PWROFF_HYSTERESIS_US			CONFIG_DRM_PANTHOR_PWROFF_HYSTERESIS_US
#else
#define PWROFF_HYSTERESIS_US			800
#endif
#ifdef CONFIG_DRM_PANTHOR_MCU_STATUS_TIMEOUT_US
#define MCU_STATUS_TIMEOUT_US			CONFIG_DRM_PANTHOR_MCU_STATUS_TIMEOUT_US
#else
#define MCU_STATUS_TIMEOUT_US			(3ULL * 1000 * 1000)
#endif
#ifdef CONFIG_DRM_PANTHOR_CSG_ROTATION_TIMEOUT_BASE_US
#define CSG_ROTATION_TIMEOUT_BASE_US		CONFIG_DRM_PANTHOR_CSG_ROTATION_TIMEOUT_BASE_US
#else
#define CSG_ROTATION_TIMEOUT_BASE_US		100000
#endif

/**
 * panthor_fw_toggle_reqs() - Toggle acknowledge bits to send an event to the FW
 * @__lock: Lock corresponding to the interface to operate on.
 * @__iface: The interface to operate on.
 * @__in_reg: Name of the register to update in the input section of the interface.
 * @__out_reg: Name of the register to take as a reference in the output section of the
 * interface.
 * @__mask: Mask to apply to the update.
 *
 * The Host -> FW event/message passing was designed to be lockless, with each side of
 * the channel having its writeable section. Events are signaled as a difference between
 * the host and FW side in the req/ack registers (when a bit differs, there's an event
 * pending, when they are the same, nothing needs attention).
 *
 * This helper allows one to update the req register based on the current value of the
 * ack register managed by the FW. Toggling a specific bit will flag an event. In order
 * for events to be re-evaluated, the interface doorbell needs to be rung.
 *
 * Concurrent accesses to the same req register is covered.
 *
 * Anything requiring atomic updates to multiple registers requires a dedicated lock.
 */
#define panthor_fw_toggle_reqs(__lock, __iface, __in_reg, __out_reg, __mask) \
	do { \
		u32 __cur_val, __new_val, __out_val; \
		scoped_guard(spinlock_irqsave, &(__lock)) {\
			__cur_val = READ_ONCE((__iface)->input->__in_reg); \
			__out_val = READ_ONCE((__iface)->output->__out_reg); \
			__new_val = ((__out_val ^ (__mask)) & (__mask)) | (__cur_val & ~(__mask)); \
			WRITE_ONCE((__iface)->input->__in_reg, __new_val); \
		} \
		trace_panthor_fw_toggle_reqs( \
			__func__, #__in_reg, #__out_reg, __cur_val, __out_val, __new_val); \
	} while (0)

#define panthor_fw_toggle_reqs64(__lock, __iface, __in_reg, __out_reg, __mask) \
	do { \
		u64 __cur_val, __new_val, __out_val; \
		scoped_guard(spinlock_irqsave, &(__lock)) {\
			__cur_val = READ_ONCE((__iface)->input->__in_reg); \
			__out_val = READ_ONCE((__iface)->output->__out_reg); \
			__new_val = ((__out_val ^ (__mask)) & (__mask)) | (__cur_val & ~(__mask)); \
			WRITE_ONCE((__iface)->input->__in_reg, __new_val); \
		} \
		trace_panthor_fw_toggle_reqs64( \
			__func__, #__in_reg, #__out_reg, __cur_val, __out_val, __new_val); \
	} while (0)

/**
 * panthor_fw_update_reqs() - Update bits to reflect a configuration change
 * @__lock: Lock corresponding to the interface to operate on.
 * @__iface: The interface to operate on.
 * @__in_reg: Name of the register to update in the input section of the interface.
 * @__val: Value to set.
 * @__mask: Mask to apply to the update.
 *
 * Some configuration get passed through req registers that are also used to
 * send events to the FW. Those req registers being updated from the interrupt
 * handler, they require special helpers to update the configuration part as well.
 *
 * Concurrent accesses to the same req register is covered.
 *
 * Anything requiring atomic updates to multiple registers requires a dedicated lock.
 */
#define panthor_fw_update_reqs(__lock, __iface, __in_reg, __val, __mask) \
	do { \
		u32 __cur_val, __new_val; \
		scoped_guard(spinlock_irqsave, &(__lock)) {\
			__cur_val = READ_ONCE((__iface)->input->__in_reg); \
			__new_val = (__cur_val & ~(__mask)) | ((__val) & (__mask)); \
			WRITE_ONCE((__iface)->input->__in_reg, __new_val); \
		} \
		trace_panthor_fw_update_reqs(__func__, #__in_reg, __cur_val, __new_val); \
	} while (0)

#define panthor_fw_update_reqs64(__lock, __iface, __in_reg, __val, __mask) \
	do { \
		u64 __cur_val, __new_val; \
		scoped_guard(spinlock_irqsave, &(__lock)) {\
			__cur_val = READ_ONCE((__iface)->input->__in_reg); \
			__new_val = (__cur_val & ~(__mask)) | ((__val) & (__mask)); \
			WRITE_ONCE((__iface)->input->__in_reg, __new_val); \
		} \
		trace_panthor_fw_update_reqs64(__func__, #__in_reg, __cur_val, __new_val); \
	} while (0)

#define panthor_fw_update_cs_reqs(__ptdev, __cs_iface_input, __val, __mask) \
	do { \
		u32 __cur_val, __new_val; \
		scoped_guard(spinlock_irqsave, &(__ptdev)->fw_cs_iface_lock) {\
			__cur_val = READ_ONCE((__cs_iface_input)->req); \
			__new_val = (__cur_val & ~(__mask)) | ((__val) & (__mask)); \
			WRITE_ONCE((__cs_iface_input)->req, __new_val); \
		} \
	} while (0)

void *iface_fw_to_cpu_addr(struct panthor_device *ptdev, u32 mcu_va);
int panthor_fw_wait_acks(struct panthor_device *ptdev, const u32 *req_ptr,
				const u32 *ack_ptr, u32 req_mask, u32 *acked,
				u32 timeout_ms, u32 csg_suspend_id_bm);


struct panthor_fw_section *panthor_get_fw_image_section(
			struct panthor_device *ptdev,
			u64 gpu_va, u64 size, bool is_protected);
void *panthor_get_glb_iface_cpu_addr(struct panthor_device *ptdev,
					    u64 glb_iface_gpu_va,
					    u64 glb_iface_size);
const char *panthor_fw_mcu_status(struct panthor_device *ptdev);
#endif
