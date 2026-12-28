# Start here

This guide explains the IBIS tracker firmware from the reset to the last byte on the air. It assumes basic C. Every file name is a link into the source.

## Follow one sample in the debugger

Start in **BmsCore_OnCellsReady**, then step into **Battery_Process**. To see the slow services in execution order, open **App_RunScheduledTasks**.

| Breakpoint | What to watch |
|---|---|
| [app_main.c line 329](../../1_Init/app_main.c#L329) | Direct calls in the BLE task. Each if checks its own period. |
| [bq76952_sm.c line 2973](../../2_AFE_Layer/bq76952_sm.c#L2973) | Sixteen signed millivolt readings before software trims. |
| [bms_core.c line 2614](../../2_AFE_Layer/bms_core.c#L2614) | The cell array after trims and conditional skew correction, the bit mask and the last available CC3 current. |
| [bms_models.c line 438](../../4_Models/bms/bms_models.c#L438) | Compare scan.meanV before the filter with filteredMean_V after it. |
| [asw_batt_soc_vol_based_est_V003.c line 924](../../4_Models/generated/soc_v003/asw_batt_soc_vol_based_est_V003.c#L924) | Voltage build. Read the actual mean cell voltage supplied to V003. |
| [asw_batt_soc_current_based_est_V001.c line 719](../../4_Models/generated/soc_current_v001/asw_batt_soc_current_based_est_V001.c#L719) | Current build. Watch drop_V, the corrected voltage and the amperes assigned on the next line. |
| [asw_batt_stt_machine_V002.c line 1039](../../4_Models/generated/stt_v002/asw_batt_stt_machine_V002.c#L1039) | Accepted cell extremes in volts, measured current, button and link state at V002. |
| [bms_telemetry.c line 577](../../3_BLE/bms_telemetry.c#L577) | Compare reading->channelMv with displayFilter.outputMv before packing the BLE frame. |

Optimized builds may inline functions or remove local variables. Use the host tests named ports in models.test and models_current.test to inspect a repeatable example.

## The firmware in five sentences

1. A BQ76952 (the **AFE**, analog front end) measures the cells and thermistors. The CC2340R52 (the **MCU**) reads it over I2C.
2. Every 10 ms a high priority software interrupt runs [bms_core.c](../../2_AFE_Layer/bms_core.c): it moves the I2C work on, and the models run after the cell burst. The core checks protections on the published reading.
3. Charging stops when the pin DIO23 goes Low. Only `BmsCore_ApplyCharge()` writes that pin.
4. Everything slow (flash, Bluetooth, display, buzzer) runs in one FreeRTOS task, through direct calls in `App_RunScheduledTasks()` in [app_main.c](../../1_Init/app_main.c).
5. Core work can preempt the BLE task. Verify timing on the board under flash, interrupt and BLE load.

## In which order to read

| Step | Read | Then open | You should be able to answer |
|---|---|---|---|
| 1 | [01 Architecture](01_COMPLETE_ARCHITECTURE.md) | the folder list | Which file owns the charge pin? |
| 2 | [02 Boot](02_BOOT_AND_INITIALIZATION.md) | [main_freertos.c](../../1_Init/main_freertos.c), [app_main.c](../../1_Init/app_main.c) | What already works before Bluetooth starts? |
| 3 | [03 Scheduler](03_SCHEDULER_AND_TIMING.md) | [bms_scheduler.c](../../1_Init/bms_scheduler.c) | Why does nothing ever wait? |
| 4 | [04 Recovery](04_RECOVERY_AND_WATCHDOG.md) | [system_recovery.c](../../7_Recovery/system_recovery.c), [watchdog.c](../../7_Recovery/watchdog.c) | What survives a reset? |
| 5 | [05 AFE driver](05_AFE_DRIVER.md) | [bq76952_sm.c](../../2_AFE_Layer/bq76952_sm.c) | What happens if the AFE does not answer? |
| 6 | [06 Data flow](06_BATTERY_DATA_FLOW.md) | [bms_core.c](../../2_AFE_Layer/bms_core.c) | Where does a cell voltage go? |
| 7 | [07 Protection](07_PROTECTION_AND_FAULTS.md) | [bms_faults.h](../../2_AFE_Layer/bms_faults.h) | Which faults stop a charge? |
| 8 | [08 Algorithms](08_ALGORITHM_DATA_FLOW.md) | [bms_models.c](../../4_Models/bms/bms_models.c) | How does the SOC get from volts or amps? |
| 9 | [09 Bluetooth](09_BLE_TELEMETRY.md) | [bms_telemetry.c](../../3_BLE/bms_telemetry.c) | Where does byte 14 of frame `0xA7` come from? |
| 10 | [10 Storage](10_STORAGE_AND_FAULT_LOG.md) | [bms_fault_log.c](../../5_Storage/bms_fault_log.c) | What if the power fails during a write? |

Look things up in: [11 Variables](11_GLOBAL_VARIABLE_DICTIONARY.md), [12 Structures and pointers](12_STRUCTURES_AND_POINTERS.md) with the [exact layouts](12B_STRUCTURE_LAYOUTS.md), [13 Magic numbers](13_MAGIC_NUMBERS_AND_CONSTANTS.md), [17 Functions](17_FUNCTION_REFERENCE.md).

About this project: [14 Memory](14_MEMORY_OPTIMIZATION.md), [15 Build](15_BUILD_CONFIGURATION.md), [16 Tests and open checks](16_TEST_AND_VALIDATION_REPORT.md), [18 What changed](18_CHANGES_AND_MIGRATION.md).

## Names in the code

| Pattern | Meaning | Example |
|---|---|---|
| `BmsCore_GetReading()` | public function of module `BmsCore` | declared in `bms_core.h` |
| `Afe_Poll()` | private (`static`) function | only in `bq76952_sm.c` |
| `core_tick`, `afe_work`, `cfg_live`, `flt_pend` | private variable of one file | the prefix names the file |
| `packMv`, `ntcDc`, `delayTicks`, `ageS` | the unit is in the name | mV, 0.1 degC, 10 ms ticks, seconds |
| `rtDW_...`, `rtVxx_...` | generated by MATLAB | do not rename |

Units used everywhere: **mV**, **mA** (or 10 mA on the air), **0.1 degC** (`Dc`), **10 ms ticks** in the core, **ms** in the BLE task. A positive current charges the pack.

## C words you will meet

- **static** in front of a function or a file-level variable: only this file can use it. In front of a variable inside a function: it keeps its value between calls and lives in SRAM, not on the stack.
- **volatile**: the value can change behind the compiler's back, because an interrupt writes it. The compiler must read it from memory every time. It does not make a longer operation safe; see *atomic*.
- **atomic**: cannot be interrupted half way. On the Cortex-M0+ a single aligned read or write of 1, 2 or 4 bytes is atomic. `x++` is not (read, add, write), and neither is copying a structure.
- **extern**: "this exists in another file". The generated models declare their inputs like this, and our wrapper defines them.
- **const** pointer argument, `const BmsAfe_Reading *reading`: this function may look but not change.
- **callback**: you hand a function's address to somebody who calls it later. See chapter 12.
