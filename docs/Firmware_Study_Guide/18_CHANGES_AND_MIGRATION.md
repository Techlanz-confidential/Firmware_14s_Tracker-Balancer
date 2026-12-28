# 18. What changed, and how to go back

## Explicit battery flow branch

Checkpoint fa1bf83 is the previous branch. The new entry point is Battery_Process. BmsCore_OnCellsReady builds its named BatteryInput. See chapters 6, 8 and 9 for the input and output paths.

- Chart input assignments and LiPo guards moved into V002.
- OCV tables moved into V003, where both modes can use them. V001 owns current input conversion and integration.
- The scheduler calls App_RunScheduledTasks directly. No function table is copied to RAM.
- The fault ring holds FaultSample. The flash format and BLE payload are unchanged.

Refresh the project and do a clean CCS build. The exported C files now compile directly. Old generated makefiles can refer to removed files. Do not restore the former source exclusions or include a .c file manually.

## Prior migration

Firmware 0.6.57 -> **0.6.58**, branch `refactor/unified-firmware`.

## What a user or the app notices

| Change | Effect |
|---|---|
| The algorithm is chosen when building | field 39 `buildMode` is read only; the other value is refused. Two firmware files instead of one |
| Current build advertises "current" from the first packet | before: "voltage" until the first reading |
| Reset history removed | `0xA8` bytes 16..19 and `0xAD` bytes 15..18 are 0 |
| Fault log and watchdog tasks every 300 ms instead of 333 ms | 23 % fewer wake-ups while awake |

Everything else on the air, in flash and in the protections is the same.

## Files

| Added | Why |
|---|---|
| `1_Init/bms_build_config.h` | the one place for the variant |
| `tools/make_study_reference.py` | makes chapters 11, 12B and 17 |
| `tools/hosttest/model_vectors.test`, `models_current.test`, `ble/`, `vectors/` | recordings of the original behaviour |
| `docs/Firmware_Study_Guide/` | this guide |

| Removed | Replaced by |
|---|---|
| `3_BLE/bms_telemetry_clock.h` and its test | nothing: an old second timer that no file used |
| `7_Recovery/bms_recovery.c`, `.h` | `system_recovery.c`, `.h` and `watchdog.c`, `.h` (merged before this work) |

| Changed a lot | How |
|---|---|
| `4_Models/bms/bms_models.c` | one long function split into steps with one wrapper per estimator |
| `4_Models/bms/V002`, `stt_v002/...V002.h` | inputs may be constants of the build; no calculation touched |
| `2_AFE_Layer/bq76952_sm.c`, `bms_core.c` | no run-time mode, one reading less, fault events read in place |
| `1_Init/app_main.c` | task table; a task that cannot be registered now counts as a failed start |

Every larger source file starts with a flow diagram. `5_Storage/bms_flight_log.c` is still there and still switched off.

## Functions

| Before | Now |
|---|---|
| `BmsModels_SetPack(currentBased, mAh, mOhm)` | `BmsModels_SetPack(mAh, mOhm)` |
| `BmsAfe_SetCurrentMode()`, `BmsTlm_CurrentMode()` | `BMS_CURRENT_SENSING` |
| `BmsAfe_Open(index, limits)`, `BmsAfe_Latest()` | `BmsAfe_Open(index, limits, &core_snapshot)` |
| `BmsCore_TakeFaultEvent(&event, &age)` | `BmsCore_PeekFaultEvent(&age)`, `BmsCore_ReleaseFaultEvent()` |
| `BMS_BUILD_VARIANT`, `BMS_BUILD_VARIANT_VOLTAGE` | `BMS_BUILD_MODE`, `BMS_BUILD_VOLTAGE` |
| `BmsRecovery_Boot()` | `SystemRecovery_Init()` |
| `BmsRecovery_StartupMayReset(BmsRecovery_Last())` | `SystemRecovery_CanRetryStartup()` |
| `BmsRecovery_Service()`, `_Request()`, `_ResetNow()` | `SystemRecovery_Process()`, `_RequestReset()`, `_ResetNow()` |
| `BmsRecovery_KeepClock()`, `_KeptClock()`, `_NowMs()` | `SystemRecovery_SaveClock()`, `_GetSavedClock()`, `_GetTimeMs()` |
| `BmsRecovery_Last()` | removed with the reset history |

All other public functions keep their names, because the documents, the tests and the other branches use them.

## Variables

The type is no longer part of the name; the unit still is.

| Before | Now |
|---|---|
| `BmsCore_u32ProtRecoveryTicks` | `core_protRecoveryTicks` |
| `BmsSched_astTasks` | `sched_tasks` |
| `BmsFaultLog_astPend` | `flt_pend` |
| `pstReading->u32Risen` | `reading->risen` |
| `u8TaskIndex`, `s16MinMv`, `bLowPower` | `taskIndex`, `minMv`, `lowPower` |

## Compare or go back

- Nothing was committed. `git diff` shows the changes against the last commit; `git switch 12s_to_16s_Main` is the branch before.
- Your own uncommitted files of 27 December are copied to `IBIS_Trkr_Main_backup_20261227` next to the project, with a patch and the commit they belong to.
- A board: flash the 0.6.57 file. The settings and the log fit both versions. After a stored change in 0.6.58, field 39 holds the build number, which 0.6.57 reads as its algorithm.
