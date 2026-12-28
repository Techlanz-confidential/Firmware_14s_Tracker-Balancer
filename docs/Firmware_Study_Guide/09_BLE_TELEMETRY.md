# 9. Bluetooth telemetry

File: [bms_telemetry.c](../../3_BLE/bms_telemetry.c). The view of the app, with every command byte, is [BLE_APP_COMMANDS.md](../BLE_APP_COMMANDS.md). This chapter shows where the bytes come from.

## Services

| UUID | What | Direction | File |
|---|---|---|---|
| `0xFFF0` | BMS service | | `bms_telemetry.c` |
| `0xFFF3` | commands, 1 .. 20 bytes | write with response | `BmsTlm_WriteAttr` |
| `0xFFF4` | frames, always 20 bytes | notify (read returns the last frame) | `BmsTlm_Notify` |
| `0xFFB0` | signing key rotation | write, notify | [key_rotation_service.c](../../3_BLE/Security/key_rotation_service.c) |
| TI OAD service | firmware update | | SDK, [app_oad.c](../../3_BLE/Profiles/app_oad.c) |

20 bytes, because the default ATT MTU is 23 and a notification needs 3 for its header. Every phone can receive that without negotiation.

## The way of one value: a cell voltage

```text
BQ76952 0x14 -> afe_rx -> afe_work.channelMv[0] -> core_snapshot.channelMv[0]          chapter 6
     |
BmsTlm_GetReading()              copy into telemetrySample; an open cell becomes 0
     |
BmsTlm_CellFilterPush()          push a distinct scan into the three-entry history
     |
BmsTlm_CellFilterLatch()         freeze displayFilter.outputMv at slot zero
     |
BmsTlm_BuildReading(0xA1)        BmsTlm_PackCells(): bytes [2..3], low byte first
     |
bmsTlm_dataValue[20]             the frame
     |
BmsTlm_Notify()                  GATT_bm_alloc() 20 bytes from the BLE heap, copy, GATT_Notification()
     |                           refused? keep the frame, two more tries, then the peripheral fault bit 26
phone: decode() in tools/bms_dashboard/protocol.py
```

**Which voltage is transmitted?** BMS_TLM_MEDIAN_FILTER_ENABLED is on. The window depth is BMS_TLM_FILTER_DEPTH, currently three. A cell with samples 3900, 4101, 3910 mV displays 3900 on the first sample, 4000 on the second (integer average), and 3910 on the third (median). Each fitted cell has its own history. Duplicate cycle IDs are ignored. A changed map or a backwards cycle counter resets history. If the filter is disabled or no matching output exists, the frame uses the latest telemetry copy.

With an open-wire fault, the display copy may zero affected cells before filtering. The displayed zero can therefore lag the fault. No display value is written back to the model, the fault queue or the protection code.

0xA1 and 0xA2 transmit displayCell_mV in connected-channel order. The last two bytes of 0xA1 instead carry packMv divided by 10. The default pack source is STACK with applicable pack trim. With PACK gain calibration enabled the source is the PACK pin. Neither is a sum of the displayed cells. In 0xAF bytes 8 through 11, stackMv is the independent stack reading in mV. The extrema use displayCell_mV when skew correction is active or a matching filter output and valid stats cycle exist. Otherwise they use the AFE extrema.

## Which frame comes next

One frame every 100 ms. `BmsTlm_BuildNextStreamFrame()` takes the first line that applies:

1. A command waits: run it, answer `0xA6`.
2. What a command asked for: `0xAE`, `0xB6`, `0xAD`, `0xAC`, `0xA4` `0xA5` `0xB5`.
3. The slow pages, one after the other, after every fourth live set: `0xA8` `0xA9` `0xAA` `0xAB` `0xB1` `0xB3` `0xB4`.
4. The live set: `0xA1` `0xA2` `0xA3` `0xAF` `0xA7`, sharing the set number in byte 1. Filtered cells are latched at slot zero. Status and pack fields can refresh between notifications.

So the cells arrive about every 0.5 s and the slow pages about every 2.7 s. While the AFE is being configured, 3 and 4 pause for at most 4 s.

## Frames

All numbers are little endian. `r` is `telemetrySample`, a copy of `core_snapshot`. Byte 0 is the frame type, byte 1 the set number `bmsTlm_setSeq`.

### `0xA1` cells 1..8

| Bytes | Field | Type, unit | Source | Not available |
|---|---|---|---|---|
| 2..17 | cells 1..8 | u16 mV | `displayCell_mV` in the order of `cellMap` | 0 |
| 18..19 | pack voltage | u16 10 mV | `r->packMv` (the stack voltage) | |

### `0xA2` cells 9..14 and status words

| Bytes | Field | Type, unit | Source |
|---|---|---|---|
| 2..13 | cells 9..14 | u16 mV | `displayCell_mV` |
| 14..15 | AFE chip temperature | i16 0.1 degC | `r->dieTempDc` |
| 16..17 | Battery Status | bits | `r->batteryStatus`, AFE `0x12` |
| 18..19 | Alarm Status | bits | `r->alarmStatus`, AFE `0x62` |

Only 14 cells fit into `0xA1` and `0xA2`.

### `0xA3` status

| Bytes | Field | Source |
|---|---|---|
| 2, 3, 4 | Safety Status A, B, C | `r->safety[1]`, `[3]`, `[5]` |
| 5 | engine state | `r->state` (`BmsAfe_State`) |
| 6 | last error | `r->lastError` (`BmsAfe_Error`) |
| 7 | bit 0 settings written, bit 1 verified | `r->configFlags` |
| 8..9 | CRC of the thresholds on the AFE | `r->appliedCrc` |
| 10..11 | CRC of the stored thresholds | `bmsTlm_storedCrc` |
| 12 | where the thresholds came from | `bmsTlm_source` |
| 13 | I2C driver reopened | `r->busRecoveries` |
| 14..15 | failed transfers, u16 | `r->readsFailed` |
| 16..19 | uptime, u32 s | `BmsCore_UptimeSeconds()` |

If bytes 8..9 and 10..11 are the same, the AFE works with the stored limits.

### `0xAF` cell statistics

| Bytes | Field | Type, unit | Source |
|---|---|---|---|
| 2..3, 4..5 | highest, lowest cell | i16 mV | `r->afeMaxCellMv`, `afeMinCellMv`, or calculated from the filtered cells |
| 6..7 | difference | u16 mV | |
| 8..11 | stack | u32 mV | `r->stackMv` |
| 12..15 | cycle of these values | u32, 0 = never read | `r->cellStatsCycle` |
| 16 | flags: 0 read, 1 settings verified, 2 skew corrected, 3 balancing, 4 no valid sample, 5 bytes 18..19 are sent | bits | |
| 17 | early warnings | bits 0..5 | `BmsCore_WarningMask()` |
| 18..19 | cells bleeding | bits, by channel | `BmsCore_BalanceMask()` |

### `0xA7` health

| Bytes | Field | Type, unit | Source | Not available |
|---|---|---|---|---|
| 2..5 | uptime | u32 ms | `BmsCore_UptimeMs()` | |
| 6..9 | measurement cycles | u32 | `r->cycles` | 0 |
| 10..13 | 0 | | | |
| 14..15 | current | i16 10 mA, + charging | `r->cc3Current` scaled by `currentUnit` | `0x8000`; voltage build: always 0 |
| 16..19 | refused notifications | u32 | `bmsTlm_notifyFails` | |

Example: 14 = `1F`, 15 = `EF` -> `0xEF1F` -> as signed 16 bit -4321 -> -43.21 A, discharging.

### Slow pages

| Frame | Bytes | Field | Source |
|---|---|---|---|
| `0xA8` | 2..11 | heap: free, **lowest free ever**, largest block, blocks, allocations (u16 each) | `vPortGetHeapStats()` |
| | 12..13, 14, 15 | disconnects, last reason, usage storage status | `bmsTlm_disconnects`, `bmsTlm_lastReason`, `BmsUsage_StorageStatus()` |
| | 16..19 | 0, reserved (was the reset cause) | |
| `0xA9` | 2, 4, 5 | SOC %, state, ready | `r->model`; state 12 if `storageActive` |
| | 3 | `0xB1` balancing answered by the AFE, `0xB0` not yet | `BmsAfe_BalanceConfirmed()` |
| | 6..9 | cycles | `r->cycles` |
| | 10..11, 14..15 | cells asked to bleed, cells that bleed | `BmsCore_BalanceMask()`, AFE answer |
| | 12..13 | storage voltage, mV | configuration |
| | 16..19 | powered time, s | `BmsUsage_Seconds()` |
| `0xAA` | 2..13 | NTC1..NTC6, i16 0.1 degC | `r->ntcDc` |
| | 14 | enabled thermistors | configuration, 0 until measured |
| | 15 | peripheral faults: low half now, high half since start | `bmsTlm_faults`, `BmsAfe_FaultBits()` |
| | 16..19 | cycles | |
| `0xAB` | 2..5, 6..9 | active, latched faults | `r->activeAfeFaults`, `latchedAfeFaults` |
| | 10..13 | cycle of the fault sample | `r->faultSampleCycle` |
| | 14..17 | REG2 result, REG2 now, REG12 setting, REG12 command | `r->reg2Outcome` ... |
| | 18..19 | newest fault record number | `BmsFaultLog_GetSummary()` |
| `0xB1` | 2..5, 6..9 | cycle count, progress (float) | `BmsUsage_Cycles()`, `r->model.capacitySum` |
| | 14..17, 18, 19 | cycles, state of the cycle chart, sample valid | |
| `0xB3` | 2..5 | SOC percent gained since start | `r->model.socGained` |
| | 6..7, 8 | current CC3 and its unit | |
| | 9, 10 | DIO23 High, why it is Low | `BmsCore_ChargeHigh()`, `cutReasons` |
| | 11..14 | thermistors open, short, too hot, too cold | `BmsCore_GetChargeStatus()` |
| | 15, 16 | early warnings, buzzer 1 on 2 off | |
| `0xB4` | 2..3, 4..7, 8 | current, raw counts, unit | `r->cc3Current`, `cc3Counts`, `currentUnit` |
| | 9..10, 11 | shunt uOhm, age in cycles (`0xFF` never) | `BmsAfe_ShuntUohm()` |

### On request

| Frame | Command | Content | Source |
|---|---|---|---|
| `0xA4`, `0xA5`, `0xB5` | `0x10` | thresholds 0..8, 9..17, 18..28 | `bmsTlm_thresholds` |
| `0xAC` | `0x16` | one fault record in 3 parts | flash, `BmsFaultLog_Read()` |
| `0xAD` | `0x17` | advertising counters, link guard, features | `BmsAdv_GetStats()`, `bmsTlm_guard`; 15..18 are 0 (was the last reset) |
| `0xAE` | `0x18` | configuration record, 172 bytes in 11 parts; the password reads 0 | `BmsConfig_View()` |
| `0xB6` | `0x20 0x10` | custom OCV curve, 3 parts | `BmsConfig_GetCustomOcv()` |
| `0xB2` | | regulator OTP report, provisioning images only | `BmsAfe_GetOtpReport()` |
| `0xB7` | `0x21` | flight log: switched off, never sent | |
| `0xA6` | every command | [2] command, [3] result, [4..19] by command | `BmsTlm_BuildAckFrame()` |

Result codes: 0 done, 1 length, 2 unknown id, 3 out of range, 4 flash error, 5 unknown command, 6 switched off, 7 wrong state, 8 password, 9 locked for 60 s.

## Commands

```mermaid
flowchart TD
    W["GATT write 0xFFF3 -> BmsTlm_WriteAttr()"] --> L{Length right for this command?}
    L -- no --> E1[ATT error: invalid size]
    L -- yes --> Q{Queue full, 16?}
    Q -- yes --> E2[ATT error: no resources]
    Q -- no --> P[Copy into bmsTlm_cmdQueue, interrupts off]
    P --> T["next 100 ms pass: BmsTlm_Command()"]
    T --> K{Changes a setting?}
    K -- no --> D[Do it]
    K -- yes --> S[Check and stage it]
    D --> A[Answer 0xA6]
    S --> A
    S -.-> C["0x1A 1, then SW1 or automatic: Configuration state"]
    C -.-> F["BmsTelemetry_ServiceConfig(): flash, then core and AFE"]
```

The write callback does not run the command itself. It belongs to the BLE stack and must be quick; the work may include a flash write.

| Command | Does | Ends in |
|---|---|---|
| `0x10` / `0x11` / `0x12` | read / change / reset thresholds | `bms_thresholds.c`, then `BmsAfe_RequestConfig()` and `BmsCore_Set...()` |
| `0x13` / `0x14` | set / read the clock | `BmsUsage_SetEpoch()` |
| `0x15` | display supply | `BmsAfe_RequestReg2()` |
| `0x16` | fault log | `BmsFaultLog_Read()` |
| `0x17` | versions | |
| `0x18` / `0x19` / `0x1A` | read / write / submit the configuration | `bms_config.c` |
| `0x1B` | charging on or off | `BmsCore_RequestCharge()` |
| `0x1C` | reset the cycle count, two steps with SW1 | `BmsUsage_ResetCycles()` |
| `0x1D` / `0x24` | find / buzzer | `bms_find.c`, `bms_buzzer.c` |
| `0x1E` | SW1 by software, display test, Storage | `BmsCore_...` |
| `0x20` | custom OCV curve | `BmsConfig_SaveCustomOcv()` |
| `0x22` | pack gain: compiled out | |
| `0x23` | multi-point current calibration, current build | `bms_current_cal.c` |

## Advertising

20 bytes of manufacturer data, made by `BmsAdv_Encode()` in [bms_advertise.c](../../3_BLE/bms_advertise.c), layout in [bms_advertise.h](../../3_BLE/bms_advertise.h): state, SOC, pack voltage, current, coldest and hottest thermistor, lowest and highest cell, faults, peripheral faults, **[16] 1 voltage build, 2 current build** (bit 7: button), product, capacity.

## Compatibility

`tools/hosttest/ble/telemetry_frames.test` runs the real code against a fake BLE stack and compares about 2,400 lines per build with recordings of the firmware before the refactoring. They are identical but for the version number and one correction: with the current algorithm the old firmware advertised "voltage" until the first reading.
