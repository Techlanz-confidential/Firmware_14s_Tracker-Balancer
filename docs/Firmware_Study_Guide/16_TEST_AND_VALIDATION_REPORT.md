# 16. Tests and what is still open

On the explicit flow branch the host suite also checks the actual estimator input ports, current integration across a two-second gap, the three-scan display filter and a same-pass scheduler period change. The original model and BLE recordings are unchanged. TI Release builds and tools/check_nvm_layout.py passed for the 12S board in both modes. These were source builds in a clean staging directory with refreshed source lists, without signing or flashing. Board timing, runtime stack and heap use, 14S hardware, and OAD operation remain unverified.

## Earlier validation record

## What the words mean

| Word | Means |
|---|---|
| compiled | the TI compiler accepted it, the linker placed it |
| host test | the real C code ran on a PC against simulated hardware |
| machine code comparison | the TI compiler produced the same instructions before and after |
| **hardware test** | a real board did it. **None was made for this refactoring** |

## Results

| Check | Voltage | Current |
|---|---|---|
| Full build with TI Arm Clang 5.1.1, 12S | no errors | no errors |
| `check_nvm_layout.py` (SRAM, flash areas, kept SRAM, HEX) | pass | pass |
| Host tests, 12S | pass | pass |
| Host tests, 14S (in a copy) | pass | pass |
| Target build, 14S | not made: it needs the other device in the project | not made |
| Recorded model events, 12S and 14S maps, 3 and 16 cells | 1,988 the same | 2,178 the same |
| Recorded BLE frames, answers, settings | 2,408 the same | 2,423, one corrected on purpose |
| Hardware | **open** | **open** |

`python tools/hosttest/run.py` prints one line per check, 133 in all.

## The recordings

`tools/hosttest/vectors/*.txt` were made with the **original** programs before anything was changed: the voltage part from this project, the current part from `basic_ble_current_only`. Both original programs also ran against each other in current mode: no difference.

The model recording contains every change of state, SOC, readiness and cycles with its time for: LiHV, LiPo, SSB, custom curves, an unknown name; 12, 14, 3 and 16 cells; charge, constant voltage, load, throttle, landing; torn scans, missing readings of exactly 1 s, 2 min and 30 min and 10 ms more; open wires, spikes, Sleep, wake-up, SW1, configuration; slopes and currents just below, at and above the limits for one step less, exactly and one more. The curves are compared at every 0.1 mV.

To see whether the recordings notice small errors, single constants were changed on purpose in a copy: 0.2 A to 0.2005 A, 30 steps to 31, 1.00 s to 1.01 s, and others. This found two gaps in the first version of the recordings (no pause of exactly 1 s; the advertising was not covered). Both were closed. Afterwards every change was noticed.

## Renaming

About 200 private variables and many local ones got simpler names. After each step all functions were compiled without link-time optimization and compared: 418 of 418 had the same machine code, apart from the changes made on purpose.

## Where the wanted tests are

| Topic | Test |
|---|---|
| Both builds | `run.py`: AFE, core, configuration, fault log, models, frames, advertising, dashboard run twice |
| 12S and 14S | `BMS_BOARD_CELLS` in all tests |
| Fault detection and recovery, simultaneous faults | `core.test`, `faultlog.test` |
| Full fault queue, interrupted flash writes, reset during a fault | `faultlog.test` |
| I2C errors, time-outs, held bus, AFE reset, recovery | `afe.test`, 37 scenarios per build |
| Scheduler, RTC and millisecond wrap | `scheduler.test`, `usage.test` |
| Refused notifications, dead link | `ble/telemetry_frames.test`, `link_guard.test` |
| Watchdog feeding, controlled reset, start-up retry, kept clock | `recovery.test`, `recovery_service.test` |
| Low power | `core.test`, `afe.test` |
| Old configuration records, the other build's record | `config.test`, `thresholds.test` |
| Update and memory layout, keys | `check_nvm_layout.py`, `keystore.test` |

## Open: needs a board

Do these before the release, for the build you ship:

1. Start, connect, stream for an hour. Note the lowest free heap (chapter 14).
2. Cell over- and undervoltage and over- and undertemperature with a supply and a heater: DIO23, buzzer, log record, recovery.
3. Current build: charge overcurrent stops the charge and comes back after 30 s.
4. Pull a cell wire during a charge.
5. Disconnect SDA for 10 s: fault bit 31, then recovery.
6. Watchdog: a test build that blocks the BLE task must reset after 20 s. The clock must be right afterwards.
7. Sleep current. The refactoring does not change Sleep; the awake current should be slightly lower.
8. Update from 0.6.57 to 0.6.58 over Bluetooth, and a refused update with a wrong key. The clock and all settings must survive.
9. SW1, display, find, Storage.
10. Execution time of the core SWI and of the longest BLE pass (chapter 3).

## Known limits

- SRAM is 32.8 KB, not below 28 KB (chapter 14).
- 14 cells in frames and in the log, although the 14S board accepts 16 (chapter 10).
- No protection against a short circuit and no way to switch off a discharge (chapter 7).
- The default limits suit LiHV; 4.2 V packs need their own (chapter 7).
- An unknown chemistry name silently means LiHV (chapter 8).
- The watchdog does not supervise the core SWI (chapter 3).
- The tuning of the models is not in the Simulink files (chapter 8).
- The display protocol is still version 5; [PROTOCOL.md](../PROTOCOL.md) describes version 7.
