# BMS BLE commands for the mobile app

Firmware: 0.6.x, telemetry protocol 7 on `VWL_Curr_1` (protocol 6 plus command 0x1D and advertising format 3). `prod_currsense` and `feature/skyrc-charge-guard` are protocol 6: same commands without 0x1D, advertising format 2.
Config record version 4 on `prod_currsense` / `VWL_Curr_1` (current calibration writable), version 3 on `feature/skyrc-charge-guard` / `VWL_Vtg_1`.

`VWL_Curr_1` (current build) and `VWL_Vtg_1` (voltage build) speak the same protocol. They differ only where noted: threshold fields 12..17 (hardware overcurrent) and current calibration exist on the current build only. Both measure pack current with the AFE's CC3 and send it in `0xA7`, `0xB3`, `0xB4` and the advertising data.

`VWL_Vtg_1` 0.6.30 (production build) is telemetry protocol 8: protocol 7 plus the DIO23 cut-off causes and thermistor open/short/OT/UT masks in `0xB3` bytes 10..14, and all six thermistors measured (`0xAA` mask `0x3F`). 0.6.32 is protocol 9: fault log records of 80 bytes with every cell and thermistor, written only once the board clock is set (section 7).

**Settings change only in Standby.** On both builds, threshold writes (`0x11`, `0x12`), configuration writes (`0x19`) and the configuration submit (`1A 01`) are refused with ACK result 7 unless the battery is in Standby (battery state 0, not in Storage). An accepted change is staged and waits for confirmation on the pack:

- **Production build (`VWL_Vtg_1` 0.6.30 on, `BMS_CFG_REQUIRE_SW1_CONFIRM 1`):** within 12 s of the ACK, hold SW1 for 3 s while the phone stays connected. The board then enters Configuration confirmation (state 5) and saves the change to NVM. A shorter hold, a disconnect, leaving Standby or no hold within 12 s drops the change; nothing is saved. Tell the user to "hold the button for 3 seconds" after each submit.
- **Builds with `BMS_CFG_REQUIRE_SW1_CONFIRM 0`:** the board confirms by itself about 1 s later.

A saved change survives power cycles: thresholds and the configuration record are each kept in two alternating NVM slots with a sequence number and CRC, read back after every write, and loaded at boot.

All numbers are little endian. All offsets are byte offsets from 0.

## 1. Connection

| Item | Value |
|---|---|
| Device name | starts with `Vouwl` (default `VouwlBatt`) |
| Service | `0000fff0-0000-1000-8000-00805f9b34fb` |
| Command characteristic (write with response) | `0000fff3-0000-1000-8000-00805f9b34fb` |
| Data characteristic (notify) | `0000fff4-0000-1000-8000-00805f9b34fb` |
| Notification size | always 20 bytes |
| Connections | one central at a time |

Steps:
1. Scan, connect, discover services.
2. Enable notifications on `fff4`. Frames start arriving at once (one every ~333 ms).
3. Write commands to `fff3`.

Rules:
- Send one command, then wait for the ACK frame `0xA6` whose byte 2 equals your command id. Only then send the next command. A write sent while the board is still busy is refused by BLE (ATT error "insufficient resources"): retry after the ACK.
- Commands are exactly 4 bytes, except `0x13` (9 bytes) and `0x19` (4 + data length bytes). A wrong length is refused by BLE (ATT error "invalid value size").
- Encode bytes in base64 if your BLE library needs it (react-native-ble-plx does).

Every notification:
- byte 0 = frame type
- byte 1 = set sequence (same number for all frames of one measurement set)

## 2. ACK frame 0xA6 (answer to every command)

| Offset | Size | Meaning |
|---|---|---|
| 0 | 1 | `0xA6` |
| 1 | 1 | set sequence |
| 2 | 1 | command id you sent |
| 3 | 1 | result code |
| 4..19 | 16 | command-specific data (see each command) |

Result codes:

| Code | Meaning |
|---|---|
| 0 | OK |
| 1 | bad length |
| 2 | bad field id |
| 3 | out of range / refused value |
| 4 | NVM write failed |
| 5 | unknown command |
| 6 | field cannot be written in this build |
| 7 | refused: not in Standby (or waiting for save, or nothing staged) |

## 3. Command list

| Id | Bytes to write (hex) | What it does | What comes back |
|---|---|---|---|
| 0x10 | `10 00 00 00` | Read protection thresholds | ACK, then frames `0xA4` and `0xA5` |
| 0x11 | `11 id lo hi` | Set one threshold field (saved to NVM and written to the AFE) | ACK |
| 0x12 | `12 00 00 00` | Reset all thresholds to defaults (saved and applied) | ACK |
| 0x13 | `13` + 8-byte Unix seconds | Set the board clock (UTC) | ACK, data [4..11] = clock as uint64 |
| 0x14 | `14 00 00 00` | Read the board clock | ACK, data [4..11] = clock as uint64 (0 = never set) |
| 0x15 | `15 01 00 00` on, `15 00 00 00` off | SOC display / REG2 power on or off | ACK |
| 0x16 | `16 age 00 00` | Read one fault log record (age 0 = newest .. 124; .. 99 before 0.6.32), or `16 FF 00 00` for the summary only | ACK (summary), then 5 frames `0xAC` (3 before protocol 9) |
| 0x17 | `17 00 00 00` | Device info (firmware version, cell map, CRCs) | ACK with info, then frame `0xAD` |
| 0x18 | `18 00 00 00` live, `18 01 00 00` staged, `18 FF 00 00` status only | Read the configuration record | ACK with status, then 10 frames `0xAE` (none for `FF`) |
| 0x19 | `19 field index len data...` | Stage one configuration field | ACK |
| 0x1A | `1A 01 00 00` submit, `1A 00 00 00` discard | Save or drop the staged configuration | ACK |
| 0x1B | `1B 01 00 00` allow charging, `1B 00 00 00` cut off charging | Charge MOSFET (DIO23) request. Active protection faults still force it off | ACK |
| 0x1C | `1C 41 52 4D` ("ARM"), then `1C 52 53 54` ("RST") | Reset the cycle counter. Between ARM and RST the user must hold SW1 for 3 s within 12 s | ACK (RST answers 7 if SW1 was not held) |
| 0x1D | `1D 01 00 00` start, `1D 00 00 00` stop | Find my battery: REG2 on and the buzzer for 10 s (a new start restarts the 10 s). Works in any state. Protocol 7 only | ACK |

### ACK data for 0x17 (device info)

| ACK offset | Size | Meaning |
|---|---|---|
| 4, 5, 6 | 1 each | firmware major, minor, patch |
| 7 | 1 | protocol version (7; 6 on `prod_currsense`) |
| 8 | 2 | AFE device number |
| 10 | 2 | cell map (bit n = VC channel n used; 14S = `0xCFFF`) |
| 12 | 1 | AFE config flags (bit0 applied, bit1 verified) |
| 13 | 1 | REG12 config |
| 14 | 2 | CRC of thresholds on the AFE |
| 16 | 2 | CRC of thresholds stored in NVM (equal to the above when in sync) |
| 18 | 1 | thresholds source (1 NVM, 2 defaults, 3 defaults not stored) |
| 19 | 1 | AFE engine state (4 = measuring) |

### ACK data for 0x16 (fault log summary)

| ACK offset | Size | Meaning |
|---|---|---|
| 4 | 4 | newest record sequence number |
| 8 | 1 | records stored |
| 9 | 1 | log depth (125 slots from 0.6.32, at least 100 kept; 100 before) |
| 10 | 2 | write failures |
| 12 | 2 | merged events |
| 14 | 1 | write tokens |
| 15 | 1 | status (bit0 an old record was unreadable at boot, bit1 last write failed, bit2 a fault waits for the board clock) |
| 16 | 4 | fault bits waiting to be logged |

### ACK data for 0x18 (configuration status)

| ACK offset | Size | Meaning |
|---|---|---|
| 4 | 1 | edit state: 0 idle, 1 editing (something staged), 2 waiting for save |
| 5 | 1 | result of the last edit: 0 none, 1 saved, 2 expired, 3 discarded, 4 NVM write failed, 5 refused (record did not validate) |
| 6 | 1 | source |
| 7 | 1 | seconds left in the wait window |
| 8 | 4 | NVM generation (sequence) |
| 12 | 2 | CRC16 of the live record |
| 14 | 2 | record size in bytes (156) |
| 16 | 1 | number of `0xAE` parts (10) |
| 17 | 1 | 1 if a password is set |
| 18 | 1 | 1 if shunt/current calibration fields are writable |
| 19 | 1 | record version (4 on prod_currsense, 3 on skyrc) |

## 4. Frames that stream on their own (no command needed)

Regular set, about every 1.7 s: `0xA1`, `0xA2`, `0xA3`, `0xAF`, `0xA7`.
Slow pages are inserted between sets: `0xA8`, `0xA9`, `0xAA`, `0xAB`, `0xB1`, `0xB3`, `0xB4`.

### 0xA1 cells 1..8 and stack voltage

| Offset | Type | Meaning |
|---|---|---|
| 2..17 | 8 x uint16 | cells 1..8, mV (0 = open wire / not measured) |
| 18 | uint16 | stack voltage, 10 mV units |

### 0xA2 cells 9..14, die temperature, status words

| Offset | Type | Meaning |
|---|---|---|
| 2..13 | 6 x uint16 | cells 9..14, mV |
| 14 | int16 | AFE die temperature, 0.1 °C |
| 16 | uint16 | AFE Battery Status register |
| 18 | uint16 | AFE Alarm Status register |

### 0xA3 status

| Offset | Type | Meaning |
|---|---|---|
| 2 | uint8 | Safety Status A (bit2 CUV, bit3 COV, bit4 OCC, bit5 OCD1, bit6 OCD2) |
| 3 | uint8 | Safety Status B (bit4 charge over-temperature) |
| 4 | uint8 | Safety Status C (bit4 COV latch) |
| 5 | uint8 | AFE engine state (0 idle, 1 probing, 2 writing settings, 3 verifying, 4 measuring, 5 I2C recovery, 6 backoff, 7 disabling sleep, 8 switching REG2) |
| 6 | uint8 | last AFE error (0 none) |
| 7 | uint8 | config flags (bit0 applied, bit1 verified) |
| 8 | uint16 | thresholds CRC on the AFE |
| 10 | uint16 | thresholds CRC in NVM |
| 12 | uint8 | thresholds source |
| 13 | uint8 | I2C driver recoveries |
| 14 | uint16 | failed I2C reads |
| 16 | uint32 | uptime, seconds |

### 0xAF cell statistics

| Offset | Type | Meaning |
|---|---|---|
| 2 | int16 | max cell, mV |
| 4 | int16 | min cell, mV |
| 6 | uint16 | delta (max - min), mV |
| 8 | uint32 | sum of cells, mV |
| 12 | uint32 | measurement cycle of these values (0 = none yet) |
| 16 | uint8 | bit0 valid, bit1 AFE cell map verified, bit2 charger balance-lead skew corrected |

Max, min and delta are the AFE's own DASTATUS5 figures. While a charger's balance lead
skews the readings (adjacent cells reading +E and -E around a shared sense wire, only
with at least 50 mA of charge current), the firmware sets those cells to their mean
before anything uses them; bit 2 is then set and max, min and delta come from the
corrected cells, the same values the cell frames carry. The sum stays the AFE's.

### 0xA7 health and pack current

| Offset | Type | Meaning |
|---|---|---|
| 2 | uint32 | uptime, ms |
| 6 | uint32 | completed AFE cycles |
| 14 | int16 | pack current, 10 mA units, + = charging, - = discharging. `0x8000` (-32768) = not measured yet |
| 16 | uint32 | refused notifications |

Pack current in A = value / 100.

### 0xA9 SOC and battery state

| Offset | Type | Meaning |
|---|---|---|
| 2 | uint8 | SOC, % |
| 4 | uint8 | battery state: 0 standby, 2 discharge, 3 charge, 5 configuration confirmation, 6 OTA update, 11 sleep, 12 storage |
| 5 | uint8 | 1 = SOC valid, 0 = still waiting for samples |
| 6 | uint32 | measurement cycle |
| 16 | uint32 | usage seconds |

### 0xAA temperatures

| Offset | Type | Meaning |
|---|---|---|
| 2..13 | 6 x int16 | NTC 1..6 (TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG), 0.1 °C. ≤ −45.0 °C = open, ≥ 140.0 °C = short |
| 14 | uint8 | measured mask (0 = not measured yet): `0x3F` all six on the production build (TS2 included), `0x3D` before |
| 15 | uint8 | board faults: low 4 bits active, high 4 bits latched (bit0 AFE retry, bit1 I2C recovery, bit2 BLE notify error, bit3 usage storage) |
| 16 | uint32 | measurement cycle |

### 0xAB fault map

| Offset | Type | Meaning |
|---|---|---|
| 2 | uint32 | active faults (bits below) |
| 6 | uint32 | latched faults since boot (bits below) |
| 10 | uint32 | measurement cycle |
| 14 | uint8 | REG2 request outcome |
| 15 | uint8 | REG2 live state |
| 16 | uint8 | REG12 config |
| 17 | uint8 | REG12 sent |
| 18 | uint16 | newest fault log sequence (low 16 bits); when it changes, read the log |

Fault bits (active, latched, and in fault log records):

| Bit | Fault |
|---|---|
| 0 | cell overvoltage (COV / COV latch) |
| 1 | cell undervoltage (CUV) |
| 2 | charge overcurrent (OCC) |
| 3 | discharge overcurrent (OCD1 / OCD2) |
| 8 | AFE die over-temperature |
| 9 | AFE host watchdog |
| 10 | VREF fault |
| 11 | VSS fault |
| 12 | thermistor protection (includes charge over-temperature) |
| 13 | open-wire indication |
| 14 | AFE sealed (state, not a fault) |
| 15 | AFE power-on reset (state, not a fault) |
| 28 | permanent failure |
| 31 | I2C driver reopened |

### 0xB3 current detail and charge MOSFET

| Offset | Type | Meaning |
|---|---|---|
| 2 | uint32 | cumulative positive SOC points |
| 6 | int16 | raw current |
| 8 | uint8 | raw current unit: 1 = 0.1 mA, 2 = 1 mA, 3 = 10 mA, 4 = 100 mA (0 = unknown) |
| 9 | uint8 | charge MOSFET (DIO23): 1 = on (charging allowed), 0 = off (cut off) |
| 10 | uint8 | DIO23 cut-off causes, 0 = not cut: bit0 cell overvoltage (AFE COV/COV latch), bit1 charge overcurrent (AFE OCC), bit2 charge over-temperature (a thermistor), bit3 charge under-temperature (a thermistor), bit4 app command `1B 00` (protocol 8) |
| 11 | uint8 | thermistors reading open (≤ −45.0 °C), bit n = NTC n+1 (TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG) (protocol 8) |
| 12 | uint8 | thermistors reading short (≥ 140.0 °C), same bits (protocol 8) |
| 13 | uint8 | thermistors in charge over-temperature, same bits (protocol 8) |
| 14 | uint8 | thermistors in charge under-temperature, same bits (protocol 8) |
| 15..19 | | 0 |

Current in mA = raw x unit (0.1, 1, 10 or 100). Unit 0 also means the CC3 current has not been read yet.

### 0xB4 CC3 current and raw counts (after `0xB3`)

| Offset | Type | Meaning |
|---|---|---|
| 2 | int16 | CC3 current, raw (same unit as offset 8) |
| 4 | int32 | CC3 raw coulomb counter counts, ~29.56 nV each across the shunt, no gain applied |
| 8 | uint8 | unit: 1 = 0.1 mA, 2 = 1 mA, 3 = 10 mA, 4 = 100 mA (0 = unknown) |
| 9 | uint16 | shunt, µΩ, that the AFE gain was computed from (calibrated value on the current build) |
| 11 | uint8 | AFE cycles since CC3 was read (`0xFF` = not read yet) |

CC3 is read every 100 ms cycle on the current build and every 1 s on the voltage build.

### 0xB1 cycles

| Offset | Type | Meaning |
|---|---|---|
| 2 | float32 | cycle count |
| 6 | float32 | capacity sum |
| 14 | uint32 | AFE cycle |
| 18 | uint8 | cycle chart state |
| 19 | uint8 | bit0 last step valid |

### 0xA8 link and reset info

| Offset | Type | Meaning |
|---|---|---|
| 12 | uint16 | disconnects since boot |
| 14 | uint8 | last disconnect reason (HCI code) |
| 15 | uint8 | usage storage status |
| 16 | uint32 | raw MCU reset reason |

### 0xAD advertising and recovery info (only after command 0x17)

| Offset | Type | Meaning |
|---|---|---|
| 2 | uint16 | advertising updates published |
| 4 | uint16 | advertising updates refused |
| 6 | uint16 | advertising re-enables |
| 8 | uint8 | last advertising status |
| 9 | uint8 | advertising attached |
| 10 | uint8 | advertising format version |
| 11 | uint8 | fault log depth |
| 12 | uint16 | stalled-link disconnects |
| 14 | uint8 | last stalled-link status |
| 15..18 | 4 x uint8 | last self-reset: source, code, sub, minutes after boot |
| 19 | uint8 | bit7 = fields present, bit0 = watchdog running |

## 5. Protection thresholds (commands 0x10, 0x11, 0x12)

Read: send `10 00 00 00`. After the ACK you get `0xA4` (fields 0..8 at offsets 2, 4, ... 18) and `0xA5` (fields 9..17 at offsets 2, 4, ... 18). Every field is 2 bytes.

Write one field: `11 id lo hi`, value as uint16 (signed fields as their 16-bit pattern). The board checks the whole set; if the new value breaks a rule, the ACK result is 3 and nothing changes. Outside Standby the ACK result is 7. ACK 0 means staged: the value is saved in Configuration confirmation, after the 3 s SW1 hold on production builds (about 1 s later by itself where SW1 confirmation is off), so read the thresholds again (`10 00 00 00`) after that to see it applied. `12 00 00 00` (defaults) works the same way.

The voltage build has fields 0..11 only (`0xA5` carries 9..11; ACK result 2 for ids 12..17).

| Id | Name | Unit | Allowed | Default |
|---|---|---|---|---|
| 0 | covTripMv (overvoltage trip) | mV | 4100..4400 | 4250 |
| 1 | covClearMv (overvoltage recovery) | mV | below trip, at most 1012 below | 4210 |
| 2 | cuvTripMv (undervoltage trip) | mV | 2500..3200 | 2800 |
| 3 | cuvClearMv (undervoltage recovery) | mV | above trip, at most 1012 above | 3000 |
| 4 | covDelayMs (overvoltage detection time) | ms | 10..6700 | 6700 |
| 5 | cuvDelayMs (undervoltage detection time) | ms | 10..6700 | 6700 |
| 6 | fullChargeMv | mV | above cuvClear, at most covTrip | 4200 |
| 7 | otTripDc (over-temperature trip) | 0.1 °C, signed | 450..850 | 600 |
| 8 | otClearDc (over-temperature recovery) | 0.1 °C, signed | 350..(trip - 1) | 550 |
| 9 | utTripDc (under-temperature trip) | 0.1 °C, signed | -200..100 | 0 |
| 10 | utClearDc (under-temperature recovery) | 0.1 °C, signed | above trip, at most 150 | 50 |
| 11 | cellMap | bit mask | bits 0, 1, 15 set, at least 3 cells | `0xCFFF` (14S) |
| 12 | occTrip10mA (charge overcurrent) | 10 mA | 500..32700 | 3500 (35 A) |
| 13 | occDelayMs | ms | 3..419 | 419 |
| 14 | ocd1Trip10mA (discharge overcurrent 1) | 10 mA | 500..32700 | 11000 (110 A) |
| 15 | ocd1DelayMs | ms | 3..419 | 419 |
| 16 | ocd2Trip10mA (discharge overcurrent 2, fast) | 10 mA | 500..32700, at least OCD1 | 16500 (165 A) |
| 17 | ocd2DelayMs | ms | 3..419, at most OCD1 delay | 7 |

Note: a board that already has thresholds saved keeps them. To get the defaults above (for example the 6.7 s voltage detection time), send `12 00 00 00`, or set fields 4 and 5 to 6700.

Example: set overvoltage trip to 4.30 V (4300 = `0x10CC`): write `11 00 CC 10`.

## 6. Configuration record (commands 0x18, 0x19, 0x1A)

### Read

1. Send `18 00 00 00` (live record) or `18 01 00 00` (staged copy while editing).
2. ACK `0xA6` carries the status (section 3).
3. Then 10 frames `0xAE`:

| Offset | Meaning |
|---|---|
| 2 | 0 live, 1 staged |
| 3 | part number 0..9 |
| 4..19 | 16 bytes of the record (part n holds record bytes 16n .. 16n+15) |

Join parts 0..9 in order and keep the first 156 bytes. Password bytes always read as 0.

### Record layout (156 bytes)

| Offset | Field id | Name | Type | Unit / meaning | Allowed |
|---|---|---|---|---|---|
| 0 | 3 | maxChargeCurrentMa | uint32 | mA | 1..60000 |
| 4 | 4 | maxDischargeCurrentMa | uint32 | mA | 1..160000 |
| 8 | 10 | autoStorageMinutes | uint32 | minutes, 0 = off | 0..525600 |
| 12 | 19 | currentCalClampMa | int32 | clamp meter current at the last calibration, mA | >= 1 |
| 16 | 20 | currentCalAfeMa | int32 | BMS current at the last calibration, mA | >= 1 |
| 20 | 2 | capacityMah | uint16 | mAh | 500..60000 |
| 22 | 5 | balStartMv | uint16 | mV | 10..500 |
| 24 | 6 | balStopMv | uint16 | mV | 0..500, below balStart |
| 26 | 7 | balMarginMv | uint16 | mV | 0..200 |
| 28 | 8 | balMinCellMv | uint16 | mV | 3000..4200 |
| 30 | 9 | storageMv | uint16 | mV per cell | 3400..4000, above CUV trip |
| 32 | 11 | lvl1LandingDv | uint16 | pack, 0.1 V | 0..1000 |
| 34 | 12 | lvl2LandingDv | uint16 | pack, 0.1 V | 0..1000 |
| 36 | 16 | cellOffsetMv[14] | 14 x int16 | trim per cell, mV (index 0..13) | -10..10 |
| 64 | 17 | packOffsetMv | int16 | mV | -10..10 |
| 66 | 18 | shuntUohmX10 | uint16 | effective shunt, 0.1 µΩ (1100 = 110 µΩ) | 100..10000 |
| 68 | 21 | ntcNominalR[6] | 6 x uint16 | ohm at 25 °C (index 0..5) | 1000..50000 |
| 80 | 24 | cellIrMilliOhm | uint16 | mΩ | 0..65535 |
| 82 | 22 | ntcOffsetC[6] | 6 x int8 | °C (index 0..5) | -20..20 |
| 88 | 23 | ntcEnabledMask | uint8 | bit n = NTC n fitted | 0..63 |
| 89 | 1 | cellCount | uint8 | cells | 1..16 |
| 90 | 0 | chemistry | text, 11 bytes | e.g. `LiPo` | up to 10 characters |
| 101 | 13 | deviceName | text, 21 bytes | BLE name, must start with `Vouwl` | up to 20 characters |
| 122 | 14 | batteryId | text, 14 bytes | | up to 13 characters |
| 136 | 15 | password | text, 11 bytes | not writable, reads as 0 | |
| 147 | 25 | activeStartMv | uint8 | mV | 1..255, above activeStop |
| 148 | 26 | activeStopMv | uint8 | mV | 1..255, above passiveStop |
| 149 | 27 | passiveStopMv | uint8 | mV | 1..255 |
| 150 | 28 | protRecoveryMs | uint16 | AFE recovery time after a fault, ms (1 s steps) | 0..65000 |
| 152 | 29 | otDelayMs | uint16 | charge over-temperature detection time, ms (1 s steps) | 0..65000 |
| 154 | - | reserved | 2 bytes | 0 | |

Text fields end with a 0 byte.

### Write

1. Stage each changed field with `0x19`:
   - Numbers: `19 field index len value...`. `index` is the array element (0 for single values). `len` is the type size (1, 2 or 4). Value is little endian.
   - Text: `19 field offset len chars...`, at most 16 characters per command. Offset 0 clears the old text first. For longer text send a second command with `offset` = 16.
   - The first `0x19` starts an edit (state 1). Each ACK result tells you if that field value was accepted.
2. Submit: `1A 01 00 00`.
   - ACK result 0: accepted. The board saves it in Configuration confirmation, about 1 s later (state 2, then back to 0).
   - ACK result 7: the battery is not in Standby. Nothing is staged for saving.
   - ACK result 3: the record breaks a rule. Still editing: fix a field and submit again, or discard.
3. Poll `18 FF 00 00` every ~400 ms until ACK data[4] (state) is 0. Then check data[5]: 1 = saved.
4. Read the live record again (`18 00 00 00`).

Discard instead of submit: `1A 00 00 00`.

An edit with no command for 60 s is dropped. A disconnect while waiting drops the edit.

Examples:
- Capacity 30000 mAh (`0x7530`): `19 02 00 02 30 75`, then `1A 01 00 00`.
- Cell 4 offset -3 mV (`0xFFFD`, index 3): `19 10 03 02 FD FF`.
- Device name "VouwlPack1": `19 0D 00 0A 56 6F 75 77 6C 50 61 63 6B 31`.
- Protection recovery time 10 s (10000 = `0x2710`): `19 1C 00 02 10 27`.

### Current calibration (current build only: `prod_currsense`, `VWL_Curr_1`)

Do this with a steady current of at least 2 A flowing (charge or discharge) and a clamp meter on the pack lead.

1. Average the pack current from `0xA7` (offset 14, 10 mA units) over about 8 s. Use the magnitude in mA: this is `bmsMa`.
2. Read the clamp meter, in mA, as a magnitude: this is `meterMa`.
3. Check `bmsMa / meterMa` is between 0.25 and 4.
4. Stage field 19 = `meterMa` and field 20 = `bmsMa` (both int32), then submit `1A 01 00 00`.
5. The board computes the new shunt: `shunt = current shunt x bmsMa / meterMa`, saves it, and the current reading is corrected from then on.

Example: meter 40.6 A, BMS 22.74 A: `19 13 00 04 98 9E 00 00`, `19 14 00 04 D4 58 00 00`, `1A 01 00 00`.

If the same two numbers as the stored calibration are sent, nothing changes. To set the shunt directly instead, stage field 18 (`shuntUohmX10`); a shunt written in the same submit wins over the pair.

## 7. Fault log (command 0x16)

**How it works (firmware 0.6.32, protocol 9).** When a fault rises (any new bit in the section 4 fault table), the board takes a snapshot of the pack at that moment: every cell voltage, all six thermistors, the pack current, stack voltage and the AFE status. It writes that snapshot as one 80-byte record, but **only once the board clock is set** (command `0x13`). Until then the record waits in RAM (summary status bit2) and further faults are merged into it. A reset before the clock is set loses it. The record carries the real time the fault rose: the clock minus the time since the snapshot. **Set the clock on every connection** (`13` + Unix seconds); the desktop dashboard does this by itself when the board's clock reads 0.

- The first 60 s after a reset are not logged (bench and debugger transients). Protection is not affected.
- A fault that rises while a record is waiting is merged into it: its bit is ORed into "new fault bits" and "merged" counts up; the snapshot stays the one of the first fault.
- Flash wear is bounded: 2 records right after boot, then up to 8 in a burst and one per 10 minutes, at least 10 s apart.
- Storage: 125 slots in five flash pages of their own (0x79000..0x7B7FF), outside the settings NV and both OTA slots, so an OTA update keeps the log. When the log is full the oldest page (25 records) is erased, so at least 100 records are always kept.
- Upgrading from 0.6.31 or older: the first boot copies the old records (up to the newest 100) into the new log as format-1 records. They stay readable until new records push them out.

1. Send `16 FF 00 00`: summary in the ACK (section 3).
2. Send `16 age 00 00` (age 0 = newest). After the ACK you get 5 frames `0xAC`:

| Offset | Meaning |
|---|---|
| 2 | age |
| 3 | `0x50` + part (`0x50`..`0x54`), or `0x80` = no record at this age (only one frame then). Protocol 8 and older: part `0`..`2` of a 48-byte record |
| 4..19 | 16 bytes of the record |

Join parts 0..4 into an 80-byte record. Byte 77 bits 7..4 give its format: **2** = snapshot (table below); **1** = a record copied from older firmware: bytes 0..47 hold the 48-byte record (second table) and bytes 48..76 are `0xFF`. Check the CRC in bytes 78..79 in both cases.

| Offset | Type | Meaning (format 2) |
|---|---|---|
| 0 | uint32 | sequence |
| 4 | uint32 | Unix time the fault rose (never 0) |
| 8 | uint32 | new fault bits (section 4 fault table) |
| 12 | uint32 | active fault bits |
| 16 | 16 x uint16 | VC1..VC16, mV; `0xFFFF` = the channel is not a cell (cells in channel order) |
| 48 | 6 x int16 | TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG, 0.1 °C (≤ −45.0 °C open, ≥ 140.0 °C short); valid when byte 77 bit3 is set |
| 60 | int16 | pack current, 10 mA (+ charging); `-32768` = not measured |
| 62 | uint16 | stack, 10 mV |
| 64 | uint16 | Battery Status |
| 66 | uint16 | Alarm Status |
| 68 | int16 | AFE die temperature, 0.1 °C |
| 70 | 3 bytes | Safety Status A, B, C |
| 73 | uint8 | AFE state |
| 74 | uint8 | last error |
| 75 | uint8 | board faults |
| 76 | uint8 | merged events |
| 77 | uint8 | bits 7..4 format (2); bit0 cells/stack/AFE fields measured, bits 2..1 REG2 state, bit3 thermistors measured |
| 78 | uint16 | CRC16-CCITT (init 0xFFFF, poly 0x1021) over bytes 0..77 |

48-byte record (format 1, and protocol 8 or older in 3 frames):

| Offset | Type | Meaning |
|---|---|---|
| 0 | uint32 | sequence |
| 4 | uint32 | Unix time (0 if the clock was never set) |
| 8 | uint32 | uptime, s |
| 12 | uint32 | new fault bits (section 4 fault table) |
| 16 | uint32 | active fault bits |
| 20 | uint16 | Battery Status |
| 22 | uint16 | Alarm Status |
| 24 | uint16 | min cell, mV |
| 26 | uint16 | max cell, mV |
| 28 | uint16 | stack, 10 mV |
| 30 | int16 | die temperature, 0.1 °C |
| 32 | int16 | min NTC, 0.1 °C |
| 34 | int16 | max NTC, 0.1 °C |
| 36 | 3 bytes | Safety Status A, B, C |
| 39 | uint8 | AFE state |
| 40 | uint8 | last error |
| 41 | uint8 | board faults |
| 42 | uint8 | I2C recoveries |
| 43 | uint8 | merged events |
| 44 | uint8 | record version (1) |
| 45 | uint8 | flags (bit0 measured) |
| 46 | uint16 | CRC16-CCITT (init 0xFFFF, poly 0x1021) over bytes 0..45 |

## 8. Advertising data (without connecting)

Manufacturer data, company id `0xFFFF`, 17 bytes (format 3; format 2 on older builds is the same without byte 16):

| Offset | Type | Meaning |
|---|---|---|
| 0 | uint8 | format (3) |
| 1 | uint8 | bits 0..3 battery state (same numbers as `0xA9`, 12 = storage, 15 = unknown), bit4 fault, bit5 REG2 on, bit6 AFE down, bit7 measured |
| 2 | uint8 | SOC % (`0xFF` = unknown) |
| 3 | uint16 | stack voltage, 10 mV |
| 5 | int16 | pack current (CC3), 10 mA units, + = charging (`0x8000` = not measured yet) |
| 7 | int8 | coldest NTC, whole °C (`0x80` = unknown) |
| 8 | int8 | hottest NTC, whole °C (`0x80` = unknown) |
| 9 | uint16 | min cell, mV |
| 11 | uint16 | max cell, mV |
| 13 | uint16 | fault bits |
| 15 | uint8 | board faults |
| 16 | uint8 | build variant: 1 = voltage build (`VWL_Vtg_1`), 2 = current build (`VWL_Curr_1`) |

Interval: 100 ms while awake, 1285 ms in Sleep. The board stays connectable in Sleep.

## 9. Charge MOSFET (DIO23) behaviour

- `1B 01 00 00` asks for charging, `1B 00 00 00` cuts it off. Not saved: after a reset DIO23 starts High.
- The firmware forces it off while any of these is active, whatever the app asked:
  - cell overvoltage reported by the AFE (COV/COV latch; defaults ≥ 4250 mV for 6.7 s, back on ≤ 4210 mV);
  - charge overcurrent reported by the AFE (OCC; not enabled in the AFE on this board);
  - charge over-temperature on any of the six thermistors: ≥ OT trip (threshold field, default 60.0 °C) for the OT delay (config field `otDelayMs`, default 10 s), back on once that thermistor has been ≤ OT recovery (default 55.0 °C) for the same delay (production build);
  - charge under-temperature on any of the six thermistors: ≤ UT trip (default 0.0 °C) for the OT delay, back on once ≥ UT recovery (default 5.0 °C) for the same delay (production build).
- A thermistor reading open (≤ −45.0 °C) or short (≥ 140.0 °C) is not a temperature: it never cuts DIO23 (and never clears a cut it already caused). It is reported in `0xB3` bytes 11 and 12.
- The AFE's own TS1 over-temperature alarm (fault map bit 12) no longer cuts DIO23 on its own: a shorted TS1 raises it.
- Never cut by: undervoltage, discharge faults, AFE peripheral faults, open-wire, lost I2C to the AFE (DIO23 keeps its last level).
- The live level is in frame `0xB3` byte 9, the causes in byte 10.

## 10. Sleep, wake and find my battery

- **Sleep** (state 11): from Standby after 120 s with no central, no current and no balancing. The AFE may enter its SLEEP mode, the MCU reads it every 2 s and advertises every 1285 ms.
- **Wake**: any of these brings the board back to Standby (or straight to Charge/Discharge):
  - pack current above 0.1 A (the AFE wake comparator also raises ALERT at 0.5 A, which wakes the MCU at once);
  - an SW1 press;
  - a central connecting (no button needed). The first frames come at the normal 100 ms pace.
- **Faults in Sleep**: the AFE's protections keep running in SLEEP. A fault raises ALERT, which wakes the MCU at once; it acts in that cycle (DIO23 cut-off, fault log, advertising fault bits) and the chart goes to Standby. With no other activity the chart's 120 s timer returns it to Sleep even if the fault is still active. The AFE raises ALERT again only for a new fault, so a lasting fault does not keep the board awake.
- **Find my battery**: a connection that wakes the board from Sleep starts a find by itself; while connected, `1D 01 00 00` starts one and `1D 00 00 00` stops it. A find turns REG2 on (this also powers the SOC display) and sounds the buzzer once REG2 is up, for 10 s. The buzzer pattern is not implemented yet (empty hook in `6_SOC_Indicator/bms_buzzer.c`).

## 11. Storage and passive balancing

The board bleeds cells with the AFE's host-controlled balancing (about 65 mA per cell). It balances only while awake, never in AFE SLEEP, and only in two cases:

| Case | Starts | Bleeds | Ends |
|---|---|---|---|
| Standby levelling (state 0) | cell spread ≥ balStartMv (config field 5, default 50) for 1 s, lowest cell above balMinCellMv (field 8, 3400) | up to 2 highest non-adjacent cells | spread ≤ balStopMv (field 6, default 20); at once on a state change, Sleep, a fault, temperature outside 10..60 °C, DIO23 cut-off or a cell ≥ 4250 mV |
| Storage (state 12) | Sleep for autoStorageMinutes (field 10), no central, a cell more than 10 mV above max(storageMv, balMinCellMv) | up to 4 highest non-adjacent cells above that target | see below |

Storage ends:

- SW1 held 10 s → Standby;
- every cell at or below the target → Standby;
- a charger or load (Charge or Discharge) → that state;
- autoStorageMinutes set to 0 → Standby.

A connection does not end Storage. Configuration writes are refused in Storage.

Levelling keeps the board in Standby (no Sleep mid-bleed). Charge and Discharge never balance. A bleeding cell keeps its slot until it reaches its stop level or another cell is more than 10 mV higher. All balancing pauses while the AFE die is at 70 °C or more and resumes at 60 °C or less. The bleed current flows inside the stack, so it does not show in the pack current.
