# Trakr Firmware — Release Notes (`0.6.58`)

**Date:** 28/12/2026  
**Version:** `0.6.58`  
**Release:** First release test for Trakr (12S LiHV, CC2340R53, GLDO)

---

## Added and Fixed

The following features and fixes are included in this release:

| Item | Summary |
| --- | --- |
| **Multipoint calibration** | Added 5-point charge and 5-point discharge current calibration with shunt gain support (active when built with `BMS_BUILD_MODE = 2`). |
| **LiHV SOC-OCV curve** | Updated SOC-OCV curve and tuning for 12S LiHV packs. |
| **Updated fault logs** | Switched to the 48-byte frozen fault record format (up to 420 records, 16-bit age, cycle count, fault start and clear timestamps, unified frozen fault bitmap, and safe flush before reset). |
| **Corrected NTC order** | Fixed thermistor ordering to connector order (`NTC1`–`NTC6`) consistently across firmware, telemetry, fault logs, and dashboard. |
| **Usage hours fix** | Fixed usage-hour persistence and checkpoint handling. |
| **Updated SOC indicator logic** | Upgraded to protocol v8 over hardware UART (`115200` baud, `8N1`, no bit-banging) with frozen fault flags, early-warning flags, communication-error sentinels, flight-time field, and live OTA progress `%` (requires matching v8 indicator firmware). |

### Additional updates included in `0.6.58`
- Separate overtemperature and undertemperature detect/recovery delays (`1–250 s`).
- Unified dual-image MCUboot OAD support with AWS KMS signing compatibility and signing-key rotation support (`0xFFB0`).
- Added FreeRTOS heap usage readout (`Heap (FreeRTOS)`) and `Memory_*` CSV columns in `tools/bms_dashboard` (from telemetry frame `0xA8`).
- Safe SRAM trims and removal of unused voltage/NTC trim offsets.
- OTP provisioning and flight logs disabled in production defaults; `GLDO` regulator enabled.

---

## Build Modes (`BMS_BUILD_MODE`)

A single codebase supports two compile-time build variants selected in [`1_Init/bms_build_config.h`](1_Init/bms_build_config.h) (or via `-DBMS_BUILD_MODE=<1|2>` in CCS predefined symbols):

- **`BMS_BUILD_MODE = 1` (`BMS_BUILD_VOLTAGE`)**
  - Voltage-based estimation with no shunt required.
  - Battery state and SOC are calculated from cell voltages; pack current reads `0 A`.
  - Overcurrent protection, current sensor check, and multipoint current calibration are excluded from the image.
- **`BMS_BUILD_MODE = 2` (`BMS_BUILD_CURRENT`)**
  - Current-based estimation requiring the shunt resistor.
  - Battery state uses pack current (`CC3`) and SOC uses coulomb counting with OCV correction.
  - Enables overcurrent protection (`OCC`/`OCD`), current sensor fault detection, and multipoint current calibration (`0x23`).

Both modes share the same cell/pack voltage protection, temperature protection, open-wire detection, fault log, BLE protocol, balancing, storage mode, key rotation, and SOC indicator v8 logic. The active mode is reported on the air in advertising byte `[16]` (`byte & 0x7F` = `1` or `2`) and configuration field `39` (`buildMode`).

---

## Flashing & Test Notes

- **Bootloader:** Flash MCUboot (`GLDO`, AWS keystore) at `0x00000`.
- **Application:** Sign the `*_v2.bin` image through the AWS KMS signer and flash at `0x06000` with UniFlash erase mode set to **"Necessary sectors only"**.
- **SOC indicator:** Update the STM8 indicator firmware to **protocol v8 at `115200` baud, `8N1`** together with this release; older `9600`-baud firmware will drop v8 frames.
- **OTA safety:** The version gate checks only `candidate > running` and does not check `BMS_BUILD_MODE`. Always deploy updates matching the board's build mode.
- **Verification:** CCS 21.0 Release builds cleanly with `0 errors`, flash/NVM layout check passes (`LAYOUT RC: 0`), and host tests (`tools/hosttest/run.py`) pass. Full hardware bench validation is part of this first release test.
