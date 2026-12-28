# 1. Complete architecture

## Hardware

```mermaid
flowchart LR
    CELLS[12 or 14 cells] --> AFE[BQ76952 AFE]
    NTC[6 thermistors] --> AFE
    SHUNT[Shunt, current build] --> AFE
    AFE <-->|I2C 100 kHz| MCU[CC2340R52 MCU]
    AFE -->|ALERT pin| MCU
    MCU -->|DIO23| FET[Charge switch]
    SW1[Button SW1] --> MCU
    AFE -->|REG2 3.3 V, switched| DISP[SOC display J12]
    MCU -->|UART2 9600 8N2| DISP
    MCU -->|DIO7| BUZ[Buzzer]
    MCU <-->|Bluetooth LE| PHONE[Phone or dashboard]
```

DIO23 High allows charging, Low stops it. **This board has no switch for the discharge current**: overdischarge and discharge overcurrent can only be reported.

## Software

```text
                                main()  1_Init/main_freertos.c
                                   |
                      App_StackInitDoneHandler()  1_Init/app_main.c
                                   |
         +-------------------------+----------------------------------+
         | core SWI: 10 ms tick, I2C done, SW1, ALERT                 | BLE task: App_RunScheduledTasks(), every 100 ms
         | highest priority, never waits                              | may be slow
         v                                                            v
   2_AFE_Layer/bms_core.c                                       3_BLE        frames, commands, advertising, OAD
     |-- bq76952_sm.c      I2C, AFE settings, readings          5_Storage    settings, usage, fault log
     |-- 4_Models          state chart, SOC, cycles             6_SOC_Indicator  display, buzzer, find
     |-- protections, DIO23, balancing, Storage                 7_Recovery   watchdog, controlled resets
     v                                                            ^
   core_snapshot (one complete reading) -- BmsCore_GetReading() --+
                 settings the other way: BmsCore_Set...(), BmsAfe_RequestConfig()
```

There are only two places where application code runs, and one shared structure between them. That is the most important idea of this firmware.

## Who owns what

One owner for each decision, so that there is one place to look:

| Decision | Owner | Not decided anywhere else |
|---|---|---|
| Is a reading complete and trustworthy? | `Afe_ScriptDone()`, `Afe_AbsorbSafety()` in [bq76952_sm.c](../../2_AFE_Layer/bq76952_sm.c) | consumers only see published readings |
| Is there a fault, may charging go on? | `BmsCore_CheckCharge()` in [bms_core.c](../../2_AFE_Layer/bms_core.c) | the AFE's own trips are an independent second check |
| Level of DIO23 | `BmsCore_ApplyCharge()` | the app's `0x1B` only sets a request |
| Standby, Charge, Discharge, Sleep, Configuration | the generated chart [stt_v002](../../4_Models/generated/stt_v002) | |
| Storage | `BmsCore_EvalStorage()`; the chart's own Storage is parked | |
| SOC, cycles | the generated estimator, wrapped in [bms_models.c](../../4_Models/bms/bms_models.c) | |
| SOC curve and chemistry | [V003 shared OCV](../../4_Models/generated/soc_v003/asw_batt_soc_vol_based_est_V003.c) | |
| Which cells bleed | `BmsCore_UpdateBalanceSm()`; the engine checks again before it writes | |
| Limits | `BmsThresholds`, stored by [bms_thresholds.c](../../5_Storage/bms_thresholds.c) | |
| REG2 for the display | [bms_soc_display.c](../../6_SOC_Indicator/bms_soc_display.c) asks, the AFE engine switches | |
| Reset of the MCU | [system_recovery.c](../../7_Recovery/system_recovery.c) | |

## Dependencies on the TI SDK

| Class | What | Used by | Decision |
|---|---|---|---|
| 1 Mandatory for BLE | FreeRTOS, BLE stack, BLEAppUtil, ICall, GATT, NVOCMP | `1_Init`, `3_BLE`, `5_Storage` (records) | keep |
| 2 Hardware abstraction with real work in it | `I2C` (callbacks, standby constraint), `UART2` (DMA, standby), `Power`, `ECDSA`, `SHA2` | AFE engine, display, recovery, OAD | keep: rewriting them would mean rewriting wake-up, DMA and errata handling |
| 3 Thin layer | `ClockP`, `SwiP`, `HwiP`, `GPIO` | core, scheduler, short critical sections | keep: a few instructions each |
| 3 DriverLib | `rtc.h`, `ckmd.h`, `pmctl.h`, `flash.h` | time base, watchdog, reset cause, fault log | keep: direct register access |
| 5 Removed | high level `Watchdog` driver | [watchdog.c](../../7_Recovery/watchdog.c) now writes CKMD itself | TI's driver took 340 bytes of flash and 4 bytes of SRAM |
| 5 Removed | the reset reason read in telemetry (`pmctl.h`) | | with the reset history |

No SDK headers at all: [bms_fault_log.c](../../5_Storage/bms_fault_log.c), [bms_find.c](../../6_SOC_Indicator/bms_find.c), [protocol_build.c](../../6_SOC_Indicator/indicator/protocol_build.c), [key_rotation.c](../../3_BLE/Security/key_rotation.c) and the model wrappers. The battery logic in `bms_core.c` uses only class 3. That is why all of it can be tested on a PC.

`GPIO`, `ClockP` and `SwiP` were not replaced by register writes. The BLE controller, the power driver and FreeRTOS use the same timers and interrupts, so a second owner of these registers would be a source of rare faults, for a saving of a few hundred bytes at most.

## Compared with the bare-metal course (PPT+.pdf)

The course builds an STM32 driver in layers: device header, driver with a handle and configuration structure, interrupt handler with a callback, then the application. The same layers exist here:

| Course | Here |
|---|---|
| Device header with register addresses | `AFE_CMD_...` and `AFE_DM_...` at the top of `bq76952_sm.c`; TI's `hw_*.h` for the MCU |
| Peripheral initialization from a configuration structure | the table `afe_writes[]`; `IBIS_Trkr_Main.syscfg` for the MCU |
| Interrupt mode API: start, return at once, finish in the handler | `Afe_Start()`, `Afe_I2cCallback()`, `Afe_Poll()` |
| Application callback | `BmsCore_OnCellsReady()`, `BmsCore_WakeSwi()` |
| Peripheral clock enable, alternate functions | done by SysConfig and the power driver on the CC2340; do not copy the STM32 code |
