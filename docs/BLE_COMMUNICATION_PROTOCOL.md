# BLE communication protocol (protocol 10, branches `VWL_Curr_1` and `VWL_Vtg_1`)

> **Older overview (protocol 10).** For protocol 11 (firmware 0.6.56: frozen fault map, new fault log) use [BLE_APP_COMMANDS.md](BLE_APP_COMMANDS.md).

Both builds speak **Protocol 10** (`BMS_TLM_PROTOCOL = 10u`, [bms_version.h](file:///d:/Updated/basic_ble/1_Init/bms_version.h)). They share identical UUIDs, framing, commands, Pack OV/UV protections, 80-byte fault logging, and Advertising Format 5 (`Product ID` + `capacity`), differing only where noted for **current build** (`VWL_Curr_1`, `BMS_BUILD_VARIANT = 2`) vs **voltage build** (`VWL_Vtg_1`, `BMS_BUILD_VARIANT = 1`).

For full developer walkthroughs, code snippets, and UI display guidance, see [BLE_APP_COMMANDS.md](file:///d:/Updated/basic_ble/docs/BLE_APP_COMMANDS.md).

## Production vs. Testing Build Flags

| Macro | Production Default | Engineering / Test Override |
|---|---|---|
| `BMS_PRODUCT_ID` (`1_Init/bms_version.h`) | `1` (`IBIS`), `2` (`Falcon`), `3` (`Merlin`) | Compile-time per product target |
| `BMS_CFG_REQUIRE_SW1_CONFIRM` (`5_Storage/bms_config.h`) | **`1`** (3 s `SW1` hold within `12 s` in Standby required for `0x11`/`0x12`/`0x1A 01`) | `0` (auto-confirm ~1 s in Standby without `SW1`) |
| `BMS_CFG_SHUNT_CAL_ENABLE` (`5_Storage/bms_config.h`) | `1` | `0` locks calibration read-only while the stored one stays in use |
| `OAD_ENFORCE_BMS_SAFETY_GATE` (`app_oad.c`) | **`1`** (Standby/Sleep/Storage, `SOC >= 30%`, zero active AFE faults) | `0` disables pack OAD gate |
| `OAD_ENFORCE_VERSION_GATE` (`app_oad.c`) | **`1`** (rejects same-version / downgrade) | `0` allows any signed MCUboot image |
| `0x1E 01`, `0x1E 02` (`BMS_SW1_TEST_CMD_ENABLED`, `6_SOC_Indicator/bms_features.h`) | `1` | `0` compiles them out (`ACK = 5`) |

## Service and characteristics

- Custom BMS service: `0000fff0-0000-1000-8000-00805f9b34fb` (16-bit UUID `0xFFF0`)
- Command characteristic (`0xFFF3`, Write with Response): `4`, `9` (`0x13`), or `4 + len` (`0x19`) bytes. Send one command at a time; wait for its `0xA6` ACK before sending the next.
- Data characteristic (`0xFFF4`, Notify): 20 bytes per frame, `[0]` = frame type, `[1]` = set sequence.
- OAD service (`0xFFC0`): TI Dual-Image MCUboot OAD (`0x38000` slots).

## Streamed frames (`0xFFF4`, little endian)

Regular cycle (`~1.7 s` full set, one frame every `~333 ms`): `0xA1` -> `0xA2` -> `0xA3` -> `0xAF` -> `0xA7`.
Slow pages inserted after every 4 health frames: `0xA8` -> `0xA9` -> `0xAA` -> `0xAB` -> `0xB1` -> `0xB3` -> `0xB4`.

| Frame | Name | Layout (bytes `2..19`; unmentioned bytes must be ignored by parsers) |
|---|---|---|
| `0xA1` | `CELLS_A` | `[2..17]` cells 1..8 `uint16` mV (`0` open); `[18..19]` stack `uint16` 10 mV |
| `0xA2` | `CELLS_B` | `[2..13]` cells 9..14 `uint16` mV; `[14..15]` AFE die temp `int16` 0.1 °C; `[16..17]` Battery Status; `[18..19]` Alarm Status |
| `0xA3` | `STATUS` | `[2..4]` Safety Status A/B/C; `[5]` AFE engine state; `[6]` last error; `[7]` config flags (`bit0` applied, `bit1` verified); `[8..9]` applied CRC; `[10..11]` stored CRC; `[12]` thresholds source; `[13]` I2C reopens; `[14..15]` failed reads; `[16..19]` uptime `uint32` s |
| `0xA4` | `THR_A` | `[2..19]` threshold fields `0..8` |
| `0xA5` | `THR_B` | `[2..19]` fields `9..17`; `12..17` (OCC/OCD1/OCD2) read `0` with `buildMode = 1` |
| `0xB5` | `THR_C` | `[2..13]` Pack OV/UV threshold fields `18..23` (Protocol `10+`, `0x10` ACK `[4] = 3`) |
| `0xA6` | `ACK` | `[2]` command, `[3]` result (`0`–`7`), `[4..19]` command reply |
| `0xA7` | `HEALTH` | `[2..5]` uptime ms, `[6..9]` AFE cycles, `[14..15]` pack current CC3 `int16` 10 mA (`+` charge, `0x8000` unmeasured), `[16..19]` refused notifications |
| `0xAF` | `CELL_STATS` | `[2..3]` max `int16` mV, `[4..5]` min `int16` mV, `[6..7]` delta `uint16` mV, `[8..11]` AFE stack voltage (`0x34`) `uint32` mV, `[12..15]` source cycle, `[16]` flags (`bit0` valid, `bit1` map verified, `bit2` skew corrected) |
| `0xA8` | `MEMORY` | `[12..13]` disconnects, `[14]` last GAP reason, `[15]` usage NVM status, `[16..19]` raw PMCTL reset reason |
| `0xA9` | `MODEL` | `[2]` SOC %, `[4]` battery state (`0`=Standby, `2`=Discharge, `3`=Charge, `5`=ConfigConfirm, `6`=OAD, `11`=Sleep, `12`=Storage), `[5]` SOC valid, `[6..9]` model cycle, `[10..11]` requested balance mask, `[12..13]` storage target mV, `[14..15]` cells the AFE reports bleeding (valid when `[3]` = `0xB1`), `[16..19]` usage seconds |
| `0xAA` | `NTC` | `[2..13]` 6 × `int16` NTC (`NTC1`..`NTC6` of the board connector) 0.1 °C, `[14]` measured mask (`0x3F`), `[15]` peripheral faults (`3..0` active, `7..4` latched), `[16..19]` cycle |
| `0xAB` | `FAULT_MAP` | `[2..5]` active faults `uint32`, `[6..9]` latched faults `uint32` (`bit0`=COV, `bit1`=CUV, `bit2`=OCC, `bit3`=OCD, **`bit4`=Pack OV (`POV`)**, **`bit5`=Pack UV (`PUV`)**, `bit8`=DieOT, `bit9`=WDT, `bit10`=VREF, `bit11`=VSS, `bit12`=TS, `bit13`=OpenWire, `bit14`=Sealed, `bit15`=POR, `bit28`=PF, `bit31`=I2C reopen), `[10..13]` fault cycle, `[14]` REG2 outcome, `[15]` REG2 live, `[16]` REG12 config, `[17]` REG12 sent, `[18..19]` newest fault log seq low 16 bits |
| `0xB1` | `MODEL_CYC` | `[2..5]` `float32` cycle count, `[6..9]` `float32` capacity sum, `[14..17]` AFE cycle, `[18]` cycle chart state, `[19]` bit0 last step valid |
| `0xB3` | `BENCH` | `[2..5]` `socGained`, `[6..7]` `cc3Current` `int16` in unit `[8]`, `[8]` `currentUnit` (`1..4` = `0.1/1/10/100 mA`, `0` unknown), `[9]` DIO23 level (`1`=High/On, `0`=Cut), `[10]` cut mask (`bit0` COV, `bit1` OCC, `bit2` OT, `bit3` UT, `bit4` `0x1B 0`, **`bit5` Pack OV (`0x20`)**, `bit6` open wire outside Discharge, `bit7` start-up failure or no AFE data for 10 s), `[11..14]` NTC open/short/OT/UT bitmasks |
| `0xB4` | `CURRENTS` | `[2..3]` CC3 `int16`, `[4..7]` CC3 raw counts `int32` (`29.56 nV`/count), `[8]` unit `1..4`, `[9..10]` active shunt `µΩ`, `[11]` cycles since read (`0xFF` unset) |
| `0xAC` | `LOG` | `[2]` age, `[3]` part tag (`0x50..0x54` = parts `0..4` of 80-byte record; `0x00..0x02` = legacy 48-byte; `0x80` = none/damaged), `[4..19]` 16 payload bytes |
| `0xAD` | `INFO` | `[2..7]` adv pub/refused/reenabled, `[8]` last status, `[9]` attached, `[10]` adv format (`4`), `[11]` log depth (`125`), `[12..13]` stalled-link drops, `[14]` last drop status, `[15..18]` self-reset `(source, code, sub, mins)`, `[19]` `bit7`=present, `bit0`=WDT, `bit1..3`=bench test capabilities *(test build)* |
| `0xAE` | `CONFIG` | `[2]` `0` live / `1` staged, `[3]` part `0..9`, `[4..19]` 16 bytes of 156-byte `BmsConfig` (password masked `0`) |

**Threshold IDs:** `0` `covTripMv`, `1` `covClearMv`, `2` `cuvTripMv`, `3` `cuvClearMv`, `4` `covDelayMs`, `5` `cuvDelayMs`, `6` `fullChargeMv`, `7` `otTripDc`, `8` `otClearDc`, `9` `utTripDc`, `10` `utClearDc` (`7..10` signed), `11` `cellMap`; `12..17` with `buildMode = 2` only (`occTrip10mA`, `occDelayMs`, `ocd1Trip10mA`, `ocd1DelayMs`, `ocd2Trip10mA`, `ocd2DelayMs`); `18` `packOvTrip10mV`, `19` `packOvClear10mV`, `20` `packUvTrip10mV`, `21` `packUvClear10mV`, `22` `packOvDelayMs`, `23` `packUvDelayMs`.

## Commands (`0xFFF3`)

| Command | Bytes | Answer |
|---|---|---|
| `0x10` read thresholds | `10 00 00 00` | ACK (`[4] = 3` on Protocol `10+`), then `0xA4`, `0xA5`, `0xB5` |
| `0x11` set threshold | `11 id lo hi` | ACK (`7` outside Standby). In production (`SW1_CONFIRM = 1`), hold `SW1` `3 s` within `12 s` to save & apply; editing `0..3`/`11` auto-updates `18..21` as `round(cellMv * cells / 10)` |
| `0x12` defaults | `12 00 00 00` | ACK (`7` outside Standby); staged & confirmed like `0x11` |
| `0x13` set clock | `13` + `uint64` Unix s | ACK `[4..11]` = clock (`0` = invalid range rejected) |
| `0x14` read clock | `14 00 00 00` | ACK `[4..11]` = clock (`0` = unset) |
| `0x15` REG2 on/off | `15 01 00 00` / `15 00 00 00` | ACK |
| `0x16` fault log | `16 age 00 00` (`0xFF` summary) | ACK (summary: newest seq, stored, depth `125`, fails, merged, tokens, status incl. `bit2` wait-clock, pending bits), then `5 × 0xAC` (`0x50..0x54`) carrying full 80-byte record (all 16 VC cells, all 6 NTCs, POV/PUV bits) |
| `0x17` device info | `17 00 00 00` | ACK `[4..19]` + `0xAD` |
| `0x18` read config | `18 00/01/FF 00 00` | ACK status (`[14..15]=156`, `[16]=10`, `[18]=calWritable`, `[19]=4`), then `10 × 0xAE` |
| `0x19` write config | `19 id index len data...` | ACK (`7` outside Standby, `6` read-only) |
| `0x1A` commit/discard | `1A 01 00 00` / `1A 00 00 00` | ACK (`01` enters confirmation; hold `SW1` `3 s` in production) |
| `0x1B` charge MOSFET | `1B 01 00 00` / `1B 00 00 00` | ACK (faults including Pack OV override `0x1B 01`) |
| `0x1C` reset cycles | `1C 41 52 4D` -> SW1 `3 s` -> `1C 52 53 54` | ACK (`7` if `SW1` not held) |
| `0x1D` find my battery | `1D 01 00 00` / `1D 00 00 00` | ACK (`10 s` REG2 + buzzer, any state) |
| `0x22` PACK gain calibration *(switched off: ACK `5`)* | `22 01` + `uint16` meter mV, `22 02 00 00` factory trim, `22 00 00 00` status | ACK `[4]` 0 idle / 1 measuring / 2 staged / 3 failed, `[5..6]` saved, `[7..8]` staged, `[9..10]` AFE gain in use, `[11..12]` raw counts, `[13..16]` PACK mV; then `0x1A 01` + `SW1` |
| `0x1E 03` Storage mode | `1E 03 01 00` start (Standby/Sleep), `1E 03 00 00` stop | ACK `[4]` 0 ok / 1 not idle / 2 fault / 3 at target / 4 bleeding blocked, `[5..6]` target mV; every build |
| `0x1E` bench test | `1E 01 00 00` SW1 confirm, `1E 02 00 00` SOC display test | ACK (`7` nothing waits; `5` compiled out) |
| `0x23` multi-point current calibration (`buildMode = 2`) | `23 01 n 00` + `int16` BMS + `int16` meter (10 mA, + charging), `23 02 count 00` fit and stage, `23 03 00 00` no table, `23 04 n 00` read point, `23 00 00 00` status | ACK `[4]` 0 idle / 1 staged / 2 saved / 3 failed, `[5]` points in use, `[6]` 10, `[7]` refused point or `0xFF`, `[8..9]` shunt, `[10..11]` staged shunt, `[12..15]` point read |

ACK results: `0` ok, `1` bad length, `2` bad id, `3` out of range, `4` NVM write failed, `5` unknown command, `6` read-only / disabled in this build, `7` not in Standby / SW1 not held / nothing staged.

## Advertising (`31` of `31` bytes, Format 5)

`Flags` (`3 B`: `02 01 06`) + `UUID 0xFFF0` (`4 B`: `03 02 F0 FF`) + `Manufacturer 0xFFFF` (`4 + 20 B`):

| Offset | Meaning |
|---|---|
| `0` | format version: `5` (`4` omitted `[18..19]`; `3` omitted `[17..19]`; `2` omitted `[16..19]`) |
| `1` | bits `3..0` chart state (`12`=Storage, `15`=unknown), bit `4` fault active (includes Pack OV/UV), bit `5` REG2 on, bit `6` AFE down (also set after 5 s without a reading; the other values are then old), bit `7` measured |
| `2` | SOC %, `0xFF` until ready |
| `3..4` | stack, `10 mV` (`uint16`) |
| `5..6` | current (CC3), `10 mA` `int16`, `0x8000` not measured |
| `7`, `8` | coldest and hottest measured NTC, `°C` `int8`, `0x80` unknown |
| `9..10`, `11..12` | lowest and highest used cell, `mV` (`uint16`) |
| `13..14` | active fault map bits `0..15` (bit `4` Pack OV, bit `5` Pack UV) |
| `15` | peripheral fault byte (`0xAA[15]`) |
| `16` | **algorithm in use** (config field 39 `buildMode`): `1` = voltage, `2` = current |
| `17` | **product ID (`BMS_PRODUCT_ID`):** `1` = `IBIS`, `2` = `Falcon`, `3` = `Merlin` |
| `18..19` | **capacity (`uint16`):** `capacityMah / 10` (e.g. `22000 mAh` -> `2200` = `0x98 0x08`) |

Scan response carries Complete Local Name (`"Vouwl..."`), TX power (`0 dBm`), and connection interval (`50..80 ms`). Advertising interval is `100 ms` awake, `1285 ms` in Sleep (`connectable`).
