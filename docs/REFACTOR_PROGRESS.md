# Refactoring progress

Current branch update. See [the input trace](Firmware_Study_Guide/08_ALGORITHM_DATA_FLOW.md) and [updated memory figures](Firmware_Study_Guide/14_MEMORY_OPTIMIZATION.md). Both 12S modes were rebuilt. The following table is the earlier checkpoint.

Branch `refactor/unified-firmware`, firmware 0.6.58. Details: [what changed](Firmware_Study_Guide/18_CHANGES_AND_MIGRATION.md), [tests](Firmware_Study_Guide/16_TEST_AND_VALIDATION_REPORT.md), [memory](Firmware_Study_Guide/14_MEMORY_OPTIMIZATION.md).

| Phase | State |
|---|---|
| 1 Baseline, comparison of both projects, recordings of the original behaviour | done |
| 2 One code base, variant chosen when building | done |
| 3 main(), start-up, scheduler | done |
| 4, 5 AFE, measurement, protection | done; one reading copy less. No protection changed |
| 6 Model interface | done; no calculation changed. Simulink models not updated: no MATLAB |
| 7 Fault log and storage | done; format unchanged |
| 8 Telemetry and commands | done; compared byte for byte |
| 9 Display, buzzer, find | names, comments and diagrams only |
| 10 Memory | flash 6 KB less (voltage). SRAM 32,840 bytes: **the 28 KB target is not reached**, the heap must be measured first |
| 11 Tests and documentation | done |

Open:

- hardware tests, list in chapter 16
- heap measurement, then a smaller heap (chapter 14)
- watchdog supervision of the core SWI (chapter 3), needs a board
- target build for the 14S board (PC tests pass)
- display protocol version 7 ([PROTOCOL.md](PROTOCOL.md))
