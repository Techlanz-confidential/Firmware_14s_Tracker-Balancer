# IBIS tracker firmware

Battery management for 12S and 14S packs: TI CC2340R52 (Bluetooth LE) with a BQ76952 analog front end.

**First release test (`0.6.58`, `28/12/2026`):** See [Release Notes](RELEASE_NOTES.md).

**New here? Open [the study guide](docs/Firmware_Study_Guide/00_START_HERE.md).** It leads from the reset to the last byte on the air.

## Build

1. Choose the variant in [bms_build_config.h](1_Init/bms_build_config.h): voltage (no shunt) or current (shunt).
2. Open the folder in CCS, **Rebuild** (Release).
3. Check: `python tools/check_nvm_layout.py --build Release` and `python tools/hosttest/run.py`.

More in [chapter 15](docs/Firmware_Study_Guide/15_BUILD_CONFIGURATION.md).

## Where things are

| Folder | Content | Start with |
|---|---|---|
| [1_Init](1_Init) | start, task table, scheduler, build and board selection | [app_main.c](1_Init/app_main.c) |
| [2_AFE_Layer](2_AFE_Layer) | AFE driver, protection, balancing, charge switch | [bms_core.c](2_AFE_Layer/bms_core.c) |
| [3_BLE](3_BLE) | telemetry, commands, advertising, update, signing keys | [bms_telemetry.c](3_BLE/bms_telemetry.c) |
| [4_Models](4_Models) | state chart and SOC from MATLAB, with their wrappers | [bms_models.c](4_Models/bms/bms_models.c) |
| [5_Storage](5_Storage) | settings, limits, usage, fault log | [bms_fault_log.c](5_Storage/bms_fault_log.c) |
| [6_SOC_Indicator](6_SOC_Indicator) | display, buzzer, find | [bms_soc_display.c](6_SOC_Indicator/bms_soc_display.c) |
| [7_Recovery](7_Recovery) | watchdog, controlled resets | [system_recovery.c](7_Recovery/system_recovery.c) |
| [8_TI_SDK](8_TI_SDK) | TI files the project needs, most of them linked from the SDK | |
| [tools](tools) | dashboard, PC tests, update tool | [run.py](tools/hosttest/run.py) |

Pins: [IBIS_Trkr_Main.syscfg](IBIS_Trkr_Main.syscfg). Memory: [cc2340_freertos.cmd](cc2340_freertos.cmd).

## For the app developer

[Commands and frames](docs/BLE_APP_COMMANDS.md), [changes for the app](docs/APP_CHANGES_0.6.57.md), [update guide](docs/OTA_GUIDE.md), [display protocol](docs/PROTOCOL.md).
