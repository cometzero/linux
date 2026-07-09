# SPDX-License-Identifier: GPL-2.0 or MIT

config DRM_PANTHOR_AM_RESET_TIMEOUT_US
	int "Timeout value (us) for SOFT, HARD or AW_RESET to complete"
	default 20000 # microseconds
	help
	  Configures the timeout value for AM_SYSTEM reset to complete.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_IDLE_HYSTERESIS_NS
	int "Timeout value (ns) for GPU to report its idleness"
	default 10000000 # nanoseconds
	help
	  Configures the timeout value for GPU to trigger an interrupt
	  to indicate that it has become idle. This hysteresis time is
	  useful to avoid unnecessary power cycle.
	  Powering GPU off and on frequently is heavy operation and
	  might affect the performance of timing-sensitive contents.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_IDLE_HYSTERESIS_WITH_SOI_NS
	int "Timeout value (ns) for GPU to report its idleness"
	default 2000000 # nanoseconds
	help
	  Configures the timeout value for GPU to trigger an interrupt
	  to indicate that it has become idle on GPU supporting SLEEP.
	  As an intermediate power state between IDLE and powering-off
	  SLEEP is fast mode and reduces leakage power by turning off L2.
	  Hysteresis time with SLEEP can be more aggressive to achieve
	  power requirement. But it is recommended to tune the value based
	  on power and performance requirements on the target platform.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PWROFF_HYSTERESIS_US
	int "Timeout value (us) for global shader core power down timer"
	default 800 # microseconds
	help
	  Configures the timeout value for MCU to turn off shader core
	  after this hysteresis time since GPU has become idle.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_AUTOSUSPEND_TIMEOUT_MS
	int "Timeout value (ms) to wait before suspending the device"
	default 50 # milliseconds
	help
	  Configures the timeout value to wait before suspending the device
	  once the device is idle.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_DVFS_POLLING_MS
	int "Polling interval (ms) for Panthor to poll Voltage and Frequency"
	range 10 1000
	default 100 # milliseconds
	help
	  Configures the default polling interval.
	  This value determines how frequently the GPU frequency and
	  power state changes are evaluated. Valid range is 10-1000ms.
	  Lower values provide more responsive DVFS but may increase
	  overhead.
	  Higher values reduce overhead but may result in slower
	  DVFS response.

config DRM_PANTHOR_IPA_COMMAND_TIMEOUT_US
	int "Timeout value (us) for Panthor to wait for IPA command to complete"
	range 10000 100000
	default 10000 # microseconds
	help
	  Configures the default timeout value for an issued IPA command
	  to complete.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_AM_RESOURCE_GROUP_IDLE_TIMEOUT_US
	int "Timeout value (us) to wait for AM resource group to be idle"
	default 10000 # microseconds
	help
	  Configures the timeout value to wait for an AM resource group to
	  become idle.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PING_TIMEOUT_MS
	int "Timeout value (ms) for global PING request"
	default 250 # milliseconds
	help
	  Configures the timeout value for PING global request to be responded
	  if firmware is alive.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PWR_RESET_TIMEOUT_MS
	int "Timeout value (ms) to wait for a SOFT or FAST reset"
	default 500 # milliseconds
	help
	  Configures the timeout value to wait for the completion of
	  resetting a GPU subinstance.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

############################################
# ANR (Application Not Responding) Timeouts
############################################
config DRM_PANTHOR_HANDSHAKE_TIMEOUT_MS
	int "Timeout value (ms) to handshake with Arbiter"
	default 1000 # milliseconds
	help
	  Configures the timeout value for the completion of
	  VM_ARB_INIT handshaking with Arbiter.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_GPU_REQUEST_TIMEOUT_MS
	int "Timeout value (ms) to wait for GPU to be granted"
	default 4500 # milliseconds
	help
	  Configures the timeout value for GPU to be granted after
	  VM_ARB_GPU_REQUEST message is sent to Arbiter.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_RESET_PARTITION_TIMEOUT_US
	int "Timeout value (us) for an access window to be closed or opened"
	default 20000 # microseconds
	help
	  Configures the timeout value for GPU to be granted after
	  VM_ARB_GPU_REQUEST message is sent to Arbiter.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_FW_STOP_TIMEOUT_US
	int "Timeout value (us) for MCU_CONTROL disable request"
	default 1000000 # microseconds
	help
	  Configures the timeout value for disabling MCU to complete.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PROGRESS_TIMEOUT_KCYCLES
	int "Number of clock cycles for progress timeout in units of 1024 cycles"
	default 2560000 # 5 * 500 * 1024 in unit of 1024 cycles
	help
	  Configures the cycles for the expiry of global progress timer
	  which will trigger an interrupt if no progress has made
	  during the cycles.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_MCU_STATUS_TIMEOUT_US
	int "Timeout value (us) for changing MCU state"
	default 25000 # microseconds
	help
	  Configures the timeout value to wait for the completion of
	  the request to change MCU state.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_FW_BOOT_TIMEOUT_MS
	int "Timeout value (ms) to wait for firmware to boot"
	default 2000 # milliseconds
	help
	  Configures the timeout value to wait for the completion of
	  the firmware booting.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PWR_RETRACT_TIMEOUT_US
	int "Timeout value (us) to retract power control ownership"
	default 2000 # microseconds
	help
	  Configures the timeout value to wait for the completion of retracting
	  the power control ownership from firmware for a power domain.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PWR_TRANSITION_TIMEOUT_US
	int "Timeout value (us) to wait for a power transition to complete"
	default 2000000 # microseconds
	help
	  Configures the timeout value to wait for the completion of
	  powering on or off a power domain.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PWR_INSPECT_TIMEOUT_US
	int "Timeout value (us) to wait for a INSPECT request"
	default 5000 # microseconds
	help
	  Configures the timeout value to wait for the completion of
	  INSPECT command for a power domain.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_FW_REQ_TIMEOUT
	int "Timeout value (ms) to wait for firmware request"
	default 250 # milliseconds
	help
	  Configures the timeout value to wait for a firmware request to be
	  responded by the firmware.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_SCHED_TICK_PERIOD_MS
	int "Scheduler tick period (ms)"
	default 10
	help
	  Configures how frequently the scheduler evaluates what should run
	  on the GPU.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_CSG_START_TIMEOUT_MS
	int "Timeout value (ms) to wait for CSG start"
	default 400 # milliseconds
	help
	  Configures the timeout value to wait for CSG start request to be
	  acknowledged by the firmware.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_CSG_RESUME_TIMEOUT_MS
	int "Timeout value (ms) to wait for CSG resume"
	default 400 # milliseconds
	help
	  Configures the timeout value to wait for CSG resume request to be
	  acknowledged by the firmware.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_CSG_SUSPEND_TIMEOUT_MS
	int "Timeout value (ms) to wait for CSG suspend"
	default 2000 # milliseconds
	help
	  Configures the timeout value to wait for CSG suspend request to be
	  acknowledged by the firmware.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_CSG_TERMINATE_TIMEOUT_MS
	int "Timeout value (ms) to wait for CSG terminate"
	default 400 # milliseconds
	help
	  Configures the timeout value to wait for CSG terminate request to be
	  acknowledged by the firmware.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_CSG_ROTATION_TIMEOUT_BASE_US
       int "Timeout value (us) for CSG rotation"
       default 100000 # microseconds
       help
         Configures the timeout value to wait for CSG rotation to complete.
         Increase this timeout for slower platforms (e.g., FPGA) or
		 systems with lower GPU clock frequencies.

config DRM_PANTHOR_GPU_ENTER_PROTM_TIMEOUT_US
	int "Timout value (us) to wait for the GPU to enter protected mode"
	default 100000 # microseconds
	help
	  Configures the timeout value to wait for the GPU to enter protected
	  mode.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_GPU_FLUSH_PA_RANGE_TIMEOUT_US
	int "Timeout value (us) to wait for GPU PA range cache flush"
	default 100000 # microseconds
	help
	  Configures the timeout value to wait for a GPU physical-address-range
	  cache flush to complete.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_ARBITRATION_YIELD_TIMEOUT_MS
	int "Timeout value (ms) to wait for AW to yield GPU access"
	default 1000 # milliseconds
	help
	  Configures the timeout value to wait for an Access Window to yield
	  GPU access.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_ARBITRATION_REQUEST_TIMEOUT_MS
	int "Timeout value (ms) to wait before asking an AW to yield GPU access"
	default 1000 # milliseconds
	help
	  Configures the timeout value to wait before asking an Access Window
	  to yield GPU access.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PM_USAGE_COUNT_WAIT_TIMEOUT_US
	int "Timeout value (us) to wait for the RPM usage count to reach a threshold value"
	default 4500000 # microseconds
	help
	  Configures the timeout value to wait for the runtime PM usage
	  count to reach a threshold value determined by the suspend type.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PM_TRANSITION_WAIT_TIMEOUT_US
	int "Timeout value (us) to wait for PM state transition"
	default 4500000 # microseconds
	help
	  Configures the timeout value to wait for the device to transition
	  from one PM state to another.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_PM_ENABLE_WAIT_TIMEOUT_US
	int "Timeout value (us) to wait for RPM to be enabled"
	default 9000000 # microseconds
	help
	  Configures the timeout value to wait for runtime PM to be
	  re-enabled after a RPM force suspend operation. This timeout
	  must be greater than DRM_PANTHOR_GPU_REQUEST_TIMEOUT_MS converted
	  to microseconds.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_GPU_EXIT_PROTM_TIMEOUT_US
	int "Timout value (us) to wait for the GPU to exit protected mode"
	default 5000 # microseconds
	help
	  Configures the timeout value to wait for the GPU to exit protected
	  mode naturally.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_JOB_TIMEOUT_MS
	int "Timeout value (ms) to wait for XGS jobs to finish"
	default 4500 # milliseconds
	help
	  Configures the timeout value to wait for XGS jobs to finish.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_AS_ACTIVE_TIMEOUT_US
	int "Timeout value (us) to wait for an AS command to finish"
	default 100000 # microseconds
	help
	  Configures the timeout value to wait for an AS command to complete.
	  Increase this timeout for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies.

config DRM_PANTHOR_FENCE_WAIT_TIMEOUT_MS
	int "Panthor fence wait timeout in milliseconds"
	depends on DRM_PANTHOR
	default 4500
	help
	  Fence wait timeout in milliseconds.

	  The typical value is between 100 and 60000 milliseconds.
	  Higher values may be useful for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies

###########################################
# SWT (Software Watchdog Timeout) Timeouts
###########################################
config DRM_PANTHOR_FENCE_SIGNAL_TIMEOUT_MS
	int "Fence signal timeout in milliseconds"
	depends on DRM_PANTHOR
	default 10000
	help
	  Fence signal timeout in milliseconds.

	  The typical value is between 100 and 60000 milliseconds.
	  Higher values may be useful for slower platforms (e.g., FPGA) or
	  systems with lower GPU clock frequencies
