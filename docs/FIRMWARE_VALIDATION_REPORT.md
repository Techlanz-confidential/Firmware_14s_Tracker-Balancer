# Firmware validation report — 0.6.2 (`14_test`)

Date 2026-12-03. **Nothing in this report was run on hardware.** Statuses:
**Verified** (code inspection plus host test or build output), **Partially verified**, **Not verified** (needs the board or a real central), **Not implemented**.

## J12 update in firmware 0.6.3

The clean CCS Release build reported 0 errors and 128 warnings. Its map uses 174,978 bytes of application FLASH and 29,909 bytes of SRAM. All 177,026 programmed HEX bytes matched the OUT and the six NVS pages remained clear. SysConfig generated a TX-only UART on DIO20 with a 64-byte TX ring for the 50-byte 14S frame.

Host tests exercised the OTP-on startup, a refused rail request, wake-only taps and holds, the actual chart transition from Sleep to Standby, screen selection, refresh, and timed shutdown across clock wrap. Physical REG1/REG2 voltage, UART framing on the wire and the display require board verification. See the J12 procedure in `BMS_TESTER_HANDOVER_GUIDE.md`.

## Build and image for 0.6.2

| Check | Result | Status |
|---|---|---|
| Clean Release build (fresh CCS 21 import, `-Oz -flto`, TI Clang 5.1.1, SDK 9.23.00.27, SysConfig 1.26.4) | 0 errors, 128 warnings reported by CCS | Verified |
| HEX ↔ OUT | `tools/check_nvm_layout.py`: all 171,866 HEX bytes equal a fresh `tiarmobjcopy` of the OUT | Verified |
| HEX address ranges | 0x00000000–0x0002975F (application flash) and CCFG only; no data in the NV pages or older stores | Verified |
| Memory within limits | FLASH 169,818 / 471,040 B; SRAM 29,093 / 65,536 B; no overlaps | Verified |
| `.TI.noinit` reset record | UNINITIALIZED section, outside `.bss` | Verified (map) |
| Boot vectors and device configuration | Initial SP 0x20010000, reset vector matches the linked `resetISR` at 0x00024C41, all 2,048 CCFG bytes match the pre-LTO tester image | Verified |
| Flashing | not done (by instruction) | Not verified |

## Host tests (`python tools/hosttest/run.py` + dashboard tests)

All pass: thresholds, AFE engine (23 fault scenarios), fault log (incl. 44 slots and the upgrade from 32-slot records; mutation-checked), advertising, SOC display, configuration, core clock, models, usage, telemetry clock, **stalled-link guard** and **reset policy** (both mutation-checked), dashboard protocol/layout cross-check against compiled C, live panel.

## BLE and dashboard

| Item | Status |
|---|---|
| BLE initialization, advertising, single-central connection, latency-0 parameter updates | Verified (code) / Not verified (board) |
| GATT service, command length checks, one command at a time | Verified (code) |
| 20-byte frames, per-set snapshot and sequence, retries | Verified (code, host tests) |
| Packet size decision (keep 20 bytes) | Verified (analysis, `BLE_AUDIT_REPORT.md` §3) |
| Failed connection no longer counted as connected | Verified (code) / Not verified (board) |
| Stalled-link guard: terminate at 10 s, local disconnect every 10 s | Verified (host test) / Not verified (board) |
| Dashboard decoding of every frame | Verified (host tests incl. C-to-Python layout check) |
| Dashboard disconnect clears values; reconnect starts fresh; STALE marking | Verified (host tests with fake link) / Not verified (real adapter) |
| Live link 60 min, reconnects, range loss | Not verified |

## Recovery and resets (legitimate only)

| Reset cause | Condition | Status |
|---|---|---|
| BLE stack HAL assert / HCI hardware error / task stack overflow | TI-defined unrecoverable states (SDK 9.23 BLE5-Stack guide); `AssertHandler` → record → `Power_reset()` | Verified (code); Not verified (board) |
| Wedged link | 70 s of refusals after terminate + 2 local disconnects, link still present; waits ≤ 30 s for the AFE to leave CONFIG_UPDATE | Verified (host test); Not verified (board) |
| BLE start-up failure | once; a failing retry stays up | Verified (host test) |
| Hardware watchdog | BLE task without a service pass for 20 s; stalls under the debugger | Verified (code, SysConfig output); Not verified (board) |
| Reset record survives the reset and is reported once | magic + check + PMCTL system-reset gate | Verified (host test for the gate; map for placement); Not verified (board) |
| No reset for refused notifications, link loss, AFE/I2C errors, NV failures, bad commands | | Verified (code inspection: the only `Power_reset` calls are in `bms_recovery.c`) |

## Memory and hardware

| Item | Status |
|---|---|
| Linker regions match CC2340R53 (512 KB / 64 KB) and the 12 KB NVS reservation | Verified |
| 12 KB NVS sufficient (live set ~2.2 KB of 10.2 KB usable) | Verified (calculation from the NV layout) |
| NV power-loss behaviour | Verified (code) / Not verified (power-cut test) |
| SysConfig pins vs schematic (I2C, ALERT, SW1, SWD, crystals) | Verified (`SYSCONFIG_HARDWARE_CHECK.md`) |
| DCDC (dev board) / GLDO (tracker PCB) selection | Verified (SysConfig CLI output for both) |
| Buzzer DIO7 (low), MOS_SW DIO23 (high), EN DIO10 (pull-down), UART DIO20 (pull-down) / DIO22 (pull-up) | Verified (generated `ti_drivers_config.c`); safe against the LP-EM-CC2340R53 (TI board file); Not verified on hardware |
| Stack/heap at run time | Partially verified (reported over BLE; needs a board run) |

## Not implemented

Real current measurement (simulated value only), SOH, cell balancing control, dashboard auto-reconnect, buzzer and J12 indicator outputs, standalone dashboard executable. RAM/flash optimization deferred by the user.
