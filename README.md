# 14S tracker firmware

Start at [main()](1_Init/main_freertos.c), then follow [App_StackInitDoneHandler()](1_Init/app_main.c). Once startup completes, two timers drive most of the application. The acquisition timer posts a software interrupt to advance the AFE. The telemetry timer posts work to the BLE application task, which consumes published readings.

## Timer-scheduled work

| When | Where the timer is armed | Callback and work |
|---|---|---|
| Every 10 ms awake | [BmsCore_Start](2_AFE_Layer/bms_core.c) constructs `core_clock` with `Core_Tick`, then calls `ClockP_start`. | `Core_Tick` posts `core_swi`. `Core_Swi` samples SW1 and advances the AFE. I²C completions also post this SWI. |
| Every 100 ms awake or 5 s in low power | [BmsAfe_Step](2_AFE_Layer/bq76952_sm.c) tracks the next measurement deadline against the core tick. | The 32-byte cell read triggers `Core_CellsReady → BmsModels_Step`. Slower status and temperature reads follow. In low power, `Core_PlanClock` can arm a one-shot until the next reading. |
| Every 333 ms awake or 2 s in low power | [BmsTlm_StartClock](3_BLE/bms_telemetry_clock.h) constructs `bmsTlm_clock` with `startFlag = true`. | `BmsTlm_ClockTick` queues `BmsTlm_Dispatch` in the BLE application task. Open [BmsTlm_Service](3_BLE/bms_telemetry.c) for the service calls, including the J12 timeout check. |

## Follow one reading from boot to the display

| Step | File and function | What to look for |
|---|---|---|
| 1. Boot the MCU | [1_Init/main_freertos.c](1_Init/main_freertos.c) · `main` | Capture the reset reason, initialize the board, park the display TX pin, call `appMain`, then start FreeRTOS. |
| 2. Start the application | [1_Init/app_main.c](1_Init/app_main.c) · `appMain` and `App_StackInitDoneHandler` | BLE stack initialization invokes the handler. It loads thresholds, starts telemetry and the BMS core, then starts advertising and connection handling. |
| 3. Schedule acquisition | [2_AFE_Layer/bms_core.c](2_AFE_Layer/bms_core.c) · `BmsCore_Start → Core_Tick → Core_Swi` | Find the 10 ms ClockP timer here. Its callback posts the SWI. The SWI debounces SW1 and steps the AFE. `Core_PlanClock` switches to a one-shot during low-power idle periods. |
| 4. Read the battery | [2_AFE_Layer/bq76952_sm.c](2_AFE_Layer/bq76952_sm.c) · `BmsAfe_Step` | Follow the nonblocking I²C sequence through probe, configuration, verification and measurement. Each completed cell burst feeds the models. The full cycle publishes those results alongside the same cell readings. |
| 5. Calculate state and SOC | [4_Models/bms/bms_models.c](4_Models/bms/bms_models.c) · `BmsModels_Step` | Follow the [state chart wrapper](4_Models/bms/bms_chart.c) and the [generated SOC estimator](4_Models/generated/soc_v003/asw_batt_soc_vol_based_est_V003.c). `BmsCore_GetReading` gives task code a consistent copy of the measurement and model outputs. |
| 6. Dispatch the slower service | [3_BLE/bms_telemetry_clock.h](3_BLE/bms_telemetry_clock.h) · `BmsTlm_ClockTick → BmsTlm_Dispatch` | The second timer queues a call into the BLE task every 333 ms awake or 2 s in low power. |
| 7. Consume the reading | [3_BLE/bms_telemetry.c](3_BLE/bms_telemetry.c) · `BmsTlm_Service` | Follow one service pass through recovery, storage, indicator and advertising work, then telemetry. For incoming GATT commands, follow `BmsTlm_WriteAttr → BmsTlm_Command`. |
| 8. Send to J12 | [6_SOC_Indicator/bms_soc_display.c](6_SOC_Indicator/bms_soc_display.c) · `BmsSocDisplay_Service` | Follow the awake button press, guarded REG2 request, receiver boot delay and [UART frame builder](6_SOC_Indicator/indicator/protocol_build.c). The AFE layer owns the regulator write. |

## Other review paths

- **Connection and advertising.** Start with [peripheral GAP events](3_BLE/app_peripheral.c), then [connection and HCI events](3_BLE/app_connection.c) and [advertising payloads](3_BLE/bms_advertise.c).
- **Persistent settings.** [5_Storage](5_Storage) groups protection thresholds, user configuration, usage counters, fault records, CRCs and NV layout. Start with [threshold loading](5_Storage/bms_thresholds.c) for boot behavior or [configuration](5_Storage/bms_config.c) for a setting changed over BLE.
- **Faults and resets.** [7_Recovery/bms_recovery.c](7_Recovery/bms_recovery.c) handles the watchdog, retained reset record and deferred resets. [The fault log](5_Storage/bms_fault_log.c) stores battery fault history.
- **TI stack internals.** CCS shows linked SDK sources under `8_TI_SDK`. The [CCS project file](.project) records their SDK locations. The project-owned [OSAL stack entry](1_Init/osal_icall_ble.c) is under startup.
- **Board and build.** [SysConfig](IBIS_Trkr_Main.syscfg) owns board pin and peripheral configuration. The [linker script](cc2340_freertos.cmd) owns memory placement. For the host regression suite, run `python tools/hosttest/run.py` from the project root.

The [architecture and debug guide](docs/BMS_FIRMWARE_ARCHITECTURE_AND_DEBUG_GUIDE.md) gives the longer call sequence, timing and telemetry field references.
