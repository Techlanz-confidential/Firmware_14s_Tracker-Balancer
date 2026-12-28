# BMS firmware architecture and debug guide

> Written for older firmware: some names, periods and sizes have changed since 0.6.58. The current description is the [study guide](Firmware_Study_Guide/00_START_HERE.md).

Firmware 0.6.2, branch `14_test`, CC2340R53 + BQ76952 (14S), TI SimpleLink F3 SDK 9.23.00.27, FreeRTOS, TI Clang 5.1.1.
For a function-by-function walkthrough of the production source tree, see the [firmware reading guide](../README.md).

Related: [BLE_COMMUNICATION_PROTOCOL.md](BLE_COMMUNICATION_PROTOCOL.md), [MEMORY_AND_NVM_REPORT.md](MEMORY_AND_NVM_REPORT.md), [TIMING.md](TIMING.md), [NVM.md](NVM.md).

## 1. Execution model in one paragraph

There is exactly **one application RTOS task: the BLE task** (BLEAppUtil, priority 1, 1 KB stack). All BMS timing runs from a **10 ms TI ClockP timer that posts one software interrupt** (`2_AFE_Layer/bms_core.c`); that SWI runs the non-blocking BQ76952 engine (`2_AFE_Layer/bq76952_sm.c`, I2C in callback mode) and, as soon as the cell burst completes at the nominal 100 ms awake cadence, the MATLAB state chart and SOC estimator (`4_Models/bms/bms_models.c`). The BLE task reads the results through a seqlock (`BmsCore_GetReading`) on its own **333 ms ClockP** (2 s in low power) and does everything that may block: GATT, NV writes, advertising data, I2C driver reopen, recovery and the watchdog.

## 2. Boot sequence

| # | Function | File | What it does | Called by | Next | Context |
|---|---|---|---|---|---|---|
| 1 | Reset handler / C runtime init | SDK `startup_*.c`, TI Clang `_c_int00` | Vector table, `.data` copy, `.bss` zero (not `.TI.noinit`) | hardware reset | `main` | reset |
| 2 | `main()` | `1_Init/main_freertos.c` | Entry point | C runtime | 3 | synchronous |
| 3 | `BmsRecovery_Boot()` | `7_Recovery/bms_recovery.c` | Takes the previous run's reset record (trusted only after a PMCTL system reset) and clears it | `main` | 4 | synchronous |
| 4 | `RegisterAssertCback(AssertHandler)` | `1_Init/main_freertos.c` | Stack HAL asserts and HCI hardware errors → `AssertHandler` | `main` | 5 | synchronous |
| 5 | `Board_init()` | `Release/syscfg/ti_drivers_config.c` (SysConfig) | Power driver, LF crystal, DCDC/GLDO, GPIO | `main` | 6 | synchronous |
| 6 | `appMain()` → `BLEAppUtil_init(...)` | `1_Init/app_main.c`, SDK BLEAppUtil | Creates the BLE task and stack | `main` | 7 | synchronous |
| 7 | `vTaskStartScheduler()` | FreeRTOS | Starts the BLE task, timer and idle tasks | `main` | 8 | never returns |
| 8 | BLE stack init → `App_StackInitDoneHandler()` | `1_Init/app_main.c` | Runs once the stack is up | BLEAppUtil (BLE task) | 9 | task |
| 9 | `BmsThresholds_Load()` | `5_Storage/bms_thresholds.c` | Protection thresholds from NV (A/B records, CRC) or defaults | 8 | 10 | task |
| 10 | `BmsTelemetry_Start()` | `3_BLE/bms_telemetry.c` | Usage counter, fault log, config record, device name, SOC display, GATT service 0xFFF0, 333 ms ClockP, **hardware watchdog** | 8 | 11 | task (on failure: one reset, `bms_recovery.h`) |
| 11 | `BmsCore_Start()` | `2_AFE_Layer/bms_core.c` | GPIO (SW1, ALERT), I2C driver, ClockP 10 ms + SwiP; AFE engine starts at PROBE | 8 | 12 | task (failure retried each service pass) |
| 12 | `Peripheral_start()` | `3_BLE/app_peripheral.c` | Advertising set, GAP link handlers | 8 | 13 | task (failure: one deferred reset) |
| 13 | `Connection_start()` | `3_BLE/app_connection.c` | Parameter-update replies, HCI hardware error handler | 8 | runtime | task |

```mermaid
flowchart TD
    R[Reset] --> M[main]
    M --> RB[BmsRecovery_Boot: take reset record]
    RB --> A[RegisterAssertCback AssertHandler]
    A --> B[Board_init: power, LFXT, DCDC/GLDO]
    B --> AM[appMain → BLEAppUtil_init]
    AM --> S[vTaskStartScheduler]
    S --> SI[BLE task: stack init done]
    SI --> TH[BmsThresholds_Load]
    TH --> TS[BmsTelemetry_Start: GATT, 333 ms clock, watchdog]
    TS --> CS[BmsCore_Start: I2C, 10 ms ClockP + SWI]
    CS --> PS[Peripheral_start: advertising]
    PS --> CN[Connection_start]
    CN --> RUN((runtime))
    RUN --> T10[ClockP 10 ms ISR → Core_Tick → SwiP post]
    T10 --> SWI[Core_Swi: BmsAfe_Step → Battery_Process → seqlock publish]
    RUN --> T333[ClockP 333 ms ISR → BmsTlm_ClockTick → invokeFunction]
    T333 --> SV[BLE task BmsTlm_Service: recovery/watchdog, NV, adv, one notification]
    RUN --> GE[GAP/GATT events → app_peripheral / BmsTlm_WriteAttr]
    RUN --> ISR[GPIO ISRs: SW1 edge, ALERT edge → SWI]
```

## 3. Runtime

| Activity | Function (file) | Trigger | Context | Notes |
|---|---|---|---|---|
| 10 ms tick | `Core_Tick` (`bms_core.c`) | ClockP | interrupt | posts the SWI; one-shot waits in low power |
| BMS work | `Core_Swi` → `BmsAfe_Step` (`bq76952_sm.c`) → `Battery_Process` (`bms_models.c`) → `BatteryState_Step` (`asw_batt_stt_machine_V002.c`) | SWI (tick, I2C callback, GPIO) | SWI priority 0 | budget 1 ms; peak reported in 0xA7 |
| Reading hand-off | `BmsCore_GetReading` (`bms_core.c`) | BLE task | task | seqlock, 8 retries |
| BLE service | `BmsTlm_Service` (`bms_telemetry.c`) | ClockP 333 ms / 2 s → `BmsTlm_Dispatch` | BLE task | watchdog feed, deferred reset, I2C reopen, usage, fault log, config SW1 confirm, advertising, stalled-link guard, one frame |
| Commands | `BmsTlm_WriteAttr` → queued → `BmsTlm_Command` | GATT write 0xFFF3 | BLE task | one at a time, answered by 0xA6 |
| Connect / disconnect | `Peripheral_GAPConnEventHandler` (`app_peripheral.c`) → `BmsTelemetry_LinkTerminated` | GAP events | BLE task | restarts advertising |
| Advertising data | `BmsAdv_Service` (`bms_advertise.c`) | service pass, no central | BLE task | prepare/load |
| Fault log | `BmsFaultLog_Note/Write` (`bms_fault_log.c`) | service pass | BLE task | token bucket, 44 NV slots |
| Recovery | `BmsRecovery_Service/Request/ResetNow` (`bms_recovery.c`), `AssertHandler` (`1_Init/main_freertos.c`) | service pass, asserts | BLE task / any | resets only for the cases in `bms_recovery.h` |
| SW1 / ALERT | `Core_ButtonEdge`, `Core_AlertEdge` (`bms_core.c`) | GPIO interrupt | interrupt | wake the SWI |

## 4. File and dependency map

| Group | File | Responsibility | Key functions | Calls | Called by | Config |
|---|---|---|---|---|---|---|
| Startup | `1_Init/main_freertos.c` | entry, stack overflow hook, `AssertHandler` | `main`, `AssertHandler` | `BmsRecovery_*`, `appMain` | C runtime, BLE stack | `cc2340_freertos.cmd` |
| Startup | `1_Init/app_main.c` | BLEAppUtil params, start-up order | `appMain`, `App_StackInitDoneHandler` | thresholds, telemetry, core, peripheral, connection | BLEAppUtil | `IBIS_Trkr_Main.syscfg` |
| BLE app | `3_BLE/app_peripheral.c` | advertising sets, link events | `Peripheral_start`, `Peripheral_GAPConnEventHandler` | `BmsCore_SetConnected`, `BmsTelemetry_LinkTerminated`, `BmsAdv_Attach` | BLEAppUtil | SysConfig adv set |
| BLE app | `3_BLE/app_connection.c` | parameter updates (latency 0), HCI hardware error | `Connection_start` | `AssertHandler` | BLEAppUtil | |
| BLE protocol | `3_BLE/bms_telemetry.c/.h` | GATT 0xFFF0, frames, commands, service pass | `BmsTelemetry_Start`, `BmsTlm_Service`, `BmsTlm_Notify`, `BmsTlm_Command` | almost every bms module | BLE task | `bms_telemetry_clock.h` |
| BLE recovery | `3_BLE/bms_link_guard.h` | stalled-link disconnect ladder | `BmsLinkGuard_Step` | — | telemetry | |
| Recovery | `7_Recovery/bms_recovery.c/.h` | reset policy, record, watchdog | `BmsRecovery_Boot/Service/Request/ResetNow` | Power, Watchdog, PMCTL | main, app_main, telemetry | `CONFIG_WATCHDOG0`, `.TI.noinit` |
| Core | `2_AFE_Layer/bms_core.c/.h` | 10 ms ClockP, SWI, seqlock, SW1/ALERT, low power | `BmsCore_Start`, `Core_Swi`, `BmsCore_GetReading` | AFE engine, models | app_main, telemetry | GPIO in SysConfig |
| AFE | `2_AFE_Layer/bq76952_sm.c/.h` | BQ76952 probe/config/verify/measure/REG2/low power, I2C recovery | `BmsAfe_Step`, `BmsAfe_Recover`, `BmsAfe_RequestConfig`, `BmsAfe_EngineState` | TI I2C | core SWI, telemetry | `CONFIG_I2C_BMS` |
| Voltage / temperature | `bq76952_sm.c` | cell voltages (cell map), stack, six NTCs, die temp, safety status | measurement cycle ops | | | thresholds `cellMap` |
| SOC / state | `4_Models/bms/bms_models.c`, `4_Models/generated/stt_v002/asw_batt_stt_machine_V002.c`, `generated/` | MATLAB V003 SOC, V002 chart (hand-edited C exports) | `Battery_Process`, `BatteryState_Step` | generated models | core SWI | |
| Protection settings | `5_Storage/bms_thresholds.c/.h` | thresholds record, validation, CRC, NV A/B | `Load`, `Save`, `Valid`, `Crc` | NV | app_main, telemetry | `bms_nv_layout.h` |
| Faults | `5_Storage/bms_fault_log.c/.h` | 44-record NV fault log | `Note`, `Due`, `Write`, `Read` | NV | telemetry | |
| Config | `5_Storage/bms_config.c/.h` | 152-byte device configuration, staging, SW1 confirm | `Load`, `Write`, `Submit`, `Step` | NV | telemetry | |
| Usage / time | `5_Storage/bms_usage.c` | usage seconds, cycle progress, 2 min checkpoint, Unix clock | `Start`, `Update`, `SetEpoch` | NV, RTC | telemetry | |
| Advertising | `3_BLE/bms_advertise.c` | 16-byte pack summary in adverts | `BmsAdv_Service`, `BmsAdv_Encode` | GAP adv | telemetry, peripheral | |
| Indicator | `6_SOC_Indicator/bms_soc_display.c`, `6_SOC_Indicator/indicator/` | Button-operated J12 display and timed REG2 power (0.6.3) | | UART2 | telemetry | |
| NV driver | `common/Drivers/NV/nvocmp.c` (TI) | NV pages, compaction | | flash | BLE NV API | `NVOCMP_NVPAGES=6` |
| Generated | `Release/syscfg/*` | drivers, BLE config, FreeRTOS config, linker defs | | | | `IBIS_Trkr_Main.syscfg` |
| Dashboard | `tools/bms_dashboard/` | PC dashboard (bleak, Tk) | `link.py`, `protocol.py`, `live.py`, `app.py` | | | |

Balancing: not implemented (configuration fields only). Current: not measured (0xA7 carries a simulated value). SOH: not implemented.

## 5. Troubleshooting

| Issue | First file | Functions / modules | Debugging sequence |
|---|---|---|---|
| Firmware does not boot | `1_Init/main_freertos.c` | `main`, `BmsRecovery_Boot`, `Board_init`, `AssertHandler` | 1. Connect the debugger, halt: PC location. 2. Build with `BMS_RECOVERY_SPIN_ON_ASSERT=1` to stop in `AssertHandler` instead of resetting. 3. Check CCFG (DCDC vs GLDO must match the board, `IBIS_Trkr_Main.syscfg` `bmsBoard`). 4. Check the HEX was made by the same build (`tools/check_nvm_layout.py`). |
| BLE does not advertise | `3_BLE/app_peripheral.c` | `Peripheral_start`, `BmsAdv_Service`, 0xAD counters | 1. Scan with nRF Connect. 2. After a connect, read "Advertising" and "Last self-reset" in the dashboard. 3. A startup failure resets once; the record says which step (`BMS_RECOVERY_STARTUP`). |
| BLE connection fails | `3_BLE/app_connection.c` | `Connection_ConnEventHandler`, `Peripheral_GAPConnEventHandler` | 1. Dashboard event log. 2. Disconnect reason in 0xA8 (e.g. 0x3E failed to establish). 3. Check the central's parameters (latency must be 0). |
| BLE disconnects frequently | `3_BLE/bms_telemetry.c` | `BmsLinkGuard_*`, `BmsTelemetry_LinkTerminated` | 1. 0xA8 last reason: 0x08 radio/range, 0x13 PC closed, 0x16 board closed (guard). 2. "Stalled-link drops" > 0: the stack refused notifications for 10 s. 3. Heap minimum in 0xA8. 4. BLE sniffer. |
| Dashboard shows wrong values | `tools/bms_dashboard/protocol.py`, `tools/bms_compact_cli.py` | `decode`, frame layouts | 1. Run `python tools/hosttest/test_dashboard.py` (C-to-Python layout cross-check). 2. Capture raw frames with `tools/bms_compact_cli.py`. 3. Compare with `bms_telemetry.h`. |
| Cell voltage readings wrong | `2_AFE_Layer/bq76952_sm.c` | measurement ops, thresholds `cellMap` | 1. Cell map must be 0xCFFF for the 14S tracker wiring (VC13/VC14 unused). 2. 0 mV = open wire or unmapped channel. 3. Stack vs sum of cells. 4. AFE state/last error in 0xA3. |
| Temperature readings wrong | `2_AFE_Layer/bq76952_sm.c` | NTC reads, 0xAA mask | 1. Order NTC1..NTC6 of the connector: TS1, DDSG (12S) or TS2 (14S), TS3, CFETOFF, DFETOFF, DCHG (`1_Init/bms_board.h`). 2. Channels over the configured NTC count read as disabled. 3. Open ≤ −45 °C, short ≥ 140 °C in the dashboard. |
| SOC wrong | `4_Models/bms/bms_models.c` | `Battery_Process`, generated V003 | 1. "ready" needs 20 valid samples. 2. All fitted cells must be valid. 3. See the hand edits and port assignments in the C exports. |
| Protection fault triggers wrongly | `5_Storage/bms_thresholds.c`, `bq76952_sm.c` | `Valid`, config/verify, fault map | 1. Read thresholds (0x10). 2. Applied CRC = stored CRC (0xA3). 3. Safety status A/B/C (0xA3). 4. Fault log record. |
| NVM data corrupted | `5_Storage/bms_thresholds.c`, `bms_config.c`, `bms_fault_log.c` | Load paths, CRC checks | 1. Source in 0xA3 [12] (NVM / defaults). 2. Fault log status bit0 (unreadable slot). 3. Flash with "necessary sectors" erase only (mass erase wipes NV). |
| Device resets unexpectedly | `7_Recovery/bms_recovery.h` | record, 0xAD [15..18], 0xA8 PMCTL | 1. Dashboard "Last self-reset" (firmware decided, with reason) vs "Reset register" (watchdog, pin, power, debugger). 2. Watchdog = BLE task silent 20 s. 3. Stack assert cause table in the dashboard. |
| RAM overflow | `Release/IBIS_Trkr_Main.map`, `IBIS_Trkr_Main.syscfg` | heap 0x4300, stacks | 1. Heap minimum (0xA8 [6..9]); keep > 2 KB. 2. BLE task stack minimum (0xA8 [10..11]). 3. Stack overflow → assert 0x0B with the task letter. |
| Firmware does not flash | `targetConfigs/CC2340R53.ccxml` | UniFlash | 1. XDS110 connection, target power. 2. CCFG CRC is patched by the post-build `crc_tool`; use the HEX from the same build. 3. A locked debug port needs a CCFG/erase recovery in UniFlash. |
| ADC readings wrong | `bq76952_sm.c` | the AFE does the conversions; the MCU ADC is unused | 1. AFE cycles advance (0xA7). 2. Battery Status / Alarm Status (0xA2). 3. Failed reads, I2C reopens (0xA3). |

## 6. Application code size (pre-LTO baseline, linker map of 0.6.2)

BMS application (`bms/`, generated SOC model): **18,476 B code + 577 B const** of 174,852 B total code. Largest application objects:

| Object | Code | Const | RAM | Why it is large | Optimizable? |
|---|---:|---:|---:|---|---|
| `bq76952_sm.o` | 4,414 | 132 | 385 | full AFE script engine: probe, config, verify, measure, REG2, recovery | **No** (safety: protection configuration) |
| `bms_telemetry.o` | 3,792 | 24 | 416 | 15 frame layouts, 11 commands, service pass | partly (frame builders) |
| `bms_config.o` | 1,842 | 370 | 480 | 25-field record validation and staging | partly |
| `bms_chart.o` + generated SOC | 1,606 + model | | | MATLAB code, soft float | **No** (generated, unmodified by rule) |
| `bms_core.o` | 1,100 | 0 | 208 | tick, SWI, low power planning | No |
| `bms_advertise.o` | 1,120 | 9 | 117 | encode + prepare/load protocol | small |
| `bms_fault_log.o` | 1,092 | 0 | 76 | 44-slot ring, token bucket, reads records from the old 32-slot layout | **No** (fault history) |
| `bms_thresholds.o` | 982 | 0 | 0 | validation + NV A/B | **No** (protection limits) |

Largest overall: TI BLE stack libraries 87.8 KB, TI drivers/RCL/crypto 45.4 KB, FreeRTOS 12.6 KB, C runtime 10.3 KB, NVOCMP 5.7 KB. See the memory and NVM report for the Release LTO comparison.

## 7. RAM usage (pre-LTO breakdown and current total)

| Item | Bytes | Source |
|---|---:|---|
| SRAM used (static) | 29,093 of 65,536 (LTO) | map MEMORY CONFIGURATION |
| FreeRTOS heap (BLE stack dynamic memory, BLE task stack 1 KB, ICall) | 17,152 | `configTOTAL_HEAP_SIZE` 0x4300 |
| FreeRTOS kernel, idle/timer stacks, TCBs (static) | ~2,100 | `ti_freertos_config.o` minus heap |
| BLE stack + controller static | 2,868 | OneLib/StackWrapper RW |
| BMS application static | 1,906 | `bms/*.o` RW |
| NVOCMP | 677 | |
| Drivers / RCL | 1,312 | |
| Main/ISR stack | 1,024 | `.stack` |
| C runtime | 1,024 | |
| Reset record | 12 | `.TI.noinit` |

Run-time heap use is not in the map: the board reports free and minimum free heap in 0xA8. Not attributable precisely from the map: how the 17 KB heap divides between the BLE stack, ICall and the BLE task stack at run time.
