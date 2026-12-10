# BMS BLE protocol for the Flutter app

This file has two parts:

- **Part A: what to change in the app.** Read this first if the app already follows the previous BLE doc (telemetry protocol 6). Each item says where the change is (the app area and the section of the previous doc), what it was, what it is now, and exactly what to change.
- **Part B: the full protocol.** The complete reference for the current firmware. Its sections 1..8 have the same numbers and topics as the previous doc.

All numbers are little endian; all offsets are byte offsets from 0.

# Part A. What to change in the app, from the previous doc

## A.0 Summary

| # | App area | Previous doc section | Change | Needed |
|---|---|---|---|---|
| A.1 | Connect sequence | §1 Connection | read the protocol version, then set the clock, on every connection | required |
| A.2 | BLE byte handling | §1 Connection | drop base64 (Flutter writes `List<int>`) | required |
| A.3 | Scan list / advertising parser | §8 Advertising | 16 → 17 bytes, format 2 → 3, new byte 16 = build type | required |
| A.4 | ACK result handling | §2 ACK | result 7 now means "battery not idle" | required |
| A.5 | Threshold save | §5 Thresholds | not saved at once: idle only, 3 s button hold, then read back | required |
| A.6 | Configuration save | §6 Write | idle only, 3 s button hold, longer wait | required |
| A.7 | Settings screens | §5, §6 | hide overcurrent thresholds and current calibration on the voltage build | required |
| A.8 | Fault log reader | §7 Fault log | 3 frames / 48 bytes → 5 frames / 80 bytes, ages 0..124 | required |
| A.9 | Fault detail screen | §7 Fault log | new data: every cell, all six temperatures, pack current | new screen |
| A.10 | Find my battery | §3 Commands | new command `0x1D` | new button |
| A.11 | Charging status | §4 `0xB3`, §9 | new bytes 10..14: why charging is stopped, sensor faults | recommended |
| A.12 | Temperature display | §4 `0xAA` | sensor open / shorted values, all six sensors | recommended |
| A.13 | Frame dispatcher | §4 Frames | new frame `0xB4`; ignore unknown frames | required if the parser fails on unknown types |
| A.14 | Cell summary | §4 `0xAF` | new flag byte 16 bit2 | optional |

Not changed: service and characteristic UUIDs, the 4-byte command format, the ACK frame layout, commands `0x10`..`0x1C` bytes, frames `0xA1`, `0xA2`, `0xA7`, `0xA9`, `0xAB`, `0xB1`, the threshold ids and the configuration record layout.

Protocol versions (ACK of `17 00 00 00`, byte 7):

| Protocol | Board |
|---|---|
| 6 | previous doc |
| 7 | current build: items A.3, A.4, A.5 (no button hold), A.6 (no button hold), A.7, A.10, A.13, A.14 |
| 8 | voltage build, production: protocol 7 + button hold (A.5, A.6) + A.11, A.12 |
| 9 | voltage build, latest: protocol 8 + A.1 clock rule, A.8, A.9 |

## A.1 Connect sequence

- **Where:** the code that runs right after connecting (previous doc §1, "Steps").
- **Before:** enable notifications on `fff4`, then send commands.
- **Now:** enable notifications, then:
  1. send `17 00 00 00` and keep ACK byte 7 = protocol version; use it for every "protocol ≥ N" check below;
  2. send `13` + 8-byte Unix seconds (UTC), always. On protocol 9 a fault is **not saved** until the clock is set, and the battery forgets the clock when it restarts.
- **Change:** add both commands to the connect sequence, in this order, each waiting for its ACK.

## A.2 BLE byte handling

- **Where:** write and notify helpers (previous doc §1, "Rules": "Encode bytes in base64 ...").
- **Before:** the note was for react-native-ble-plx (base64 strings).
- **Now:** Flutter BLE plugins write and notify `List<int>`; no base64. Parse with `ByteData` and `Endian.little` (Part B §1).
- **Change:** no base64 anywhere.

## A.3 Scan list / advertising parser

- **Where:** scan result parser, manufacturer data, company id `0xFFFF` (previous doc §8).
- **Before:** 16 bytes, byte 0 = 2. Byte 1 state: 15 = unknown.
- **Now:** 17 bytes, byte 0 = 3. Bytes 0..15 unchanged. **New byte 16 = build: 1 voltage build, 2 current build.** Byte 1 state can also be 12 = Storage.
- **Change:**
  - accept length 16 (format 2) and 17 (format 3); do not reject 17;
  - read byte 16 only when byte 0 = 3; keep it with the device (used in A.7);
  - add state 12 "Storage" to the state names.

## A.4 ACK result handling

- **Where:** the ACK `0xA6` result-code to message mapping (previous doc §2).
- **Before:** 7 = "not now (waiting for save, or nothing staged)".
- **Now:** 7 = "refused: the battery is not idle" (also still: waiting for save / nothing pending). Sent for `0x11`, `0x12`, `0x19`, `1A 01` when battery state (`0xA9` byte 4) is not 0.
- **Change:** show "Battery must be idle (not charging, discharging or in storage) to change settings." Also disable the settings screens while `0xA9` byte 4 ≠ 0.

## A.5 Threshold save

- **Where:** the protection thresholds screen, write `11 id lo hi` and `12 00 00 00` (previous doc §5).
- **Before:** "saved to NVM and applied" at once: ACK 0 meant saved.
- **Now:** ACK 0 means **pending**, not saved.
  - Protocol ≥ 8: the user must **hold the button on the battery for 3 s within 12 s** of the ACK, phone connected, battery idle. No hold = the change is dropped.
  - Protocol 7: the battery saves it by itself about 1 s after the ACK.
- **Change:** after ACK 0:
  1. protocol ≥ 8: show "Hold the button on the battery for 3 seconds" with a 12 s countdown; protocol 7: show "Saving…";
  2. every 1 s send `10 00 00 00` and compare the value in `0xA4` / `0xA5`;
  3. value matches → "Saved"; 12 s without a match → "Not saved: the button was not held. Try again."
  Full flow: Part B §10.

## A.6 Configuration save

- **Where:** configuration screen, `19 ...` then `1A 01 00 00`, then polling `18 FF 00 00` (previous doc §6 "Write").
- **Before:** `1A 01` → ACK 0 → the board saved within about a second (state 2, then 0).
- **Now:** `1A 01` → ACK 0 → state 2 (waiting) for up to 12 s:
  - protocol ≥ 8: saved only after the 3 s button hold;
  - protocol 7: saved by itself about 1 s later.
  - `1A 01`, `0x19` answer 7 when the battery is not idle.
- **Change:** on ACK 0 show the same hold prompt as A.5. Keep polling `18 FF 00 00` (ACK byte 7 = seconds left) for up to 12 s, not a short fixed time. Result (ACK byte 5): 1 "Saved", 2 "Not saved: the button was not held", 3 cancelled, 4 save failed.

## A.7 Settings screens per build

- **Where:** thresholds list (previous doc §5, ids 12..17) and the current calibration screen (previous doc §6, "Current calibration").
- **Before:** every board had threshold ids 0..17 and current calibration.
- **Now:** the voltage build has ids 0..11 only (`0xA5` carries 9..11; `11` with id 12..17 answers 2) and no current calibration (`0x18` ACK byte 18 = 0, byte 19 = 3).
- **Change:** when advertising byte 16 = 1 or `0x18` ACK byte 18 = 0, hide threshold ids 12..17 and the calibration screen.

## A.8 Fault log reader

- **Where:** fault log download (previous doc §7).
- **Before:** `16 age 00 00` → 3 frames `0xAC`, byte 3 = part `0`, `1`, `2` → 48-byte record. Ages 0..99. Byte 3 = `0x80` → no record.
- **Now (protocol 9):** 5 frames `0xAC`, byte 3 = `0x50` + part (`0x50`..`0x54`) → 80-byte record. Ages 0..124 (use summary ACK byte 8 = records stored, byte 9 = depth). `0x80` unchanged.
  - Record byte 77 bits 7..4 = format: 2 = full record; 1 = an older record kept from before the update (bytes 0..47 are the old 48-byte layout).
  - CRC: 80-byte record over bytes 0..77, stored at 78 (was 0..45, stored at 46).
  - Summary ACK byte 15 bit2 = a fault is waiting for the clock (send `0x13`).
- **Change:**
  1. part number = byte 3 & `0x0F`; record complete after 5 parts when byte 3 & `0xF0` = `0x50`, else after 3 parts (protocol ≤ 8);
  2. loop ages up to records stored − 1, not a fixed 99;
  3. decode by size and format: 80 bytes format 2 → full table (Part B §7); 80 bytes format 1 or 48 bytes → old table;
  4. if summary status bit2 is set, send the clock and read again.

## A.9 Fault detail screen (new)

- **Where:** new screen opened from a fault in the list.
- **Now:** a format 2 record holds the time of the fault, the faults, every cell voltage (bytes 16..47, `0xFFFF` = no cell on that channel), all six temperatures (bytes 48..59), pack current (60), pack voltage (62).
- **Change:** show the cells as a list or bar chart, the six sensors with names TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG, and the current. For format 1 records show only the old fields (lowest/highest cell and temperature).

## A.10 Find my battery (new)

- **Where:** device screen (new row in previous doc §3 command list).
- **Now:** `1D 01 00 00` starts (10 s; sending it again restarts the 10 s), `1D 00 00 00` stops. ACK 0. Works in any battery state. Protocol ≥ 7 (protocol 6 answers 5 = unknown command).
- The battery's SOC display lights during a find. The buzzer sound is not in the firmware yet; the command will not change when it is added.
- **Change:** add a "Find my battery" button (and optionally "Stop") with a 10 s indicator. Hide it on protocol 6.

## A.11 Charging status (new data)

- **Where:** `0xB3` parser (previous doc §4) and the charging switch UI (previous doc §9).
- **Before:** `0xB3` byte 9 = charging allowed / stopped; bytes 10..19 = 0.
- **Now (protocol ≥ 8):** byte 10 = why charging is stopped (bit0 cell overvoltage, bit1 charge overcurrent, bit2 too hot, bit3 too cold, bit4 stopped by the app); bytes 11..14 = sensors open, shorted, too hot, too cold (bit n = sensor n+1). The battery now also stops charging when any sensor is too cold.
- **Change:** when byte 9 = 0 show the reasons from byte 10; show sensor warnings from bytes 11..12.

## A.12 Temperature display

- **Where:** `0xAA` parser (previous doc §4).
- **Before:** measured mask byte 14 = `0x3D` (sensor 2 not measured).
- **Now (protocol ≥ 8):** `0x3F`, all six. A value ≤ −45.0 °C = sensor open, ≥ 140.0 °C = sensor shorted.
- **Change:** show sensor 2; show "Open" / "Short" instead of the number at those limits; don't use those values for min/max.

## A.13 Frame dispatcher

- **Where:** the notification handler switch on byte 0 (previous doc §4).
- **Now:** new frame `0xB4` (protocol ≥ 7), diagnostics only.
- **Change:** ignore `0xB4` and any other unknown frame type; never treat it as an error.

## A.14 Cell summary flag

- **Where:** `0xAF` parser (previous doc §4).
- **Now (protocol ≥ 7):** byte 16 bit2 = cell readings corrected for a charger's balance lead.
- **Change:** optional note "Cell readings corrected for charger lead".

# Part B. Full protocol

## 1. Connection

| Item | Value |
|---|---|
| Device name | starts with `Vouwl` (default `VouwlBatt`) |
| Service | `0000fff0-0000-1000-8000-00805f9b34fb` |
| Command characteristic (write with response) | `0000fff3-0000-1000-8000-00805f9b34fb` |
| Data characteristic (notify) | `0000fff4-0000-1000-8000-00805f9b34fb` |
| Notification size | always 20 bytes |
| Connections | one phone at a time |

Steps:
1. Scan (filter on name prefix `Vouwl` or manufacturer id `0xFFFF`), connect, discover services.
2. Enable notifications on `fff4`. Frames start at once.
3. Send `17 00 00 00` (protocol version), then `13` + clock (Part A.1).
4. Write commands to `fff3` with response.

Rules:
- Send one command, wait for the ACK `0xA6` whose byte 2 equals your command id, then send the next. A write sent while the board is busy fails (ATT "insufficient resources"): retry after the ACK. Use an ACK timeout of 5 s.
- Commands are exactly 4 bytes, except `0x13` (9 bytes) and `0x19` (4 + data length). A wrong length fails (ATT "invalid value size").

Every notification: byte 0 = frame type, byte 1 = set sequence (same for all frames of one measurement set).

Flutter parsing (`dart:typed_data`):

```dart
final b = ByteData.sublistView(Uint8List.fromList(value));
final type = b.getUint8(0);
final cell1 = b.getUint16(2, Endian.little);      // uint16
final temp1 = b.getInt16(2, Endian.little) / 10;  // int16, 0.1 °C
// set clock: 0x13 + uint64 Unix seconds
final clk = ByteData(9)
  ..setUint8(0, 0x13)
  ..setUint64(1, DateTime.now().millisecondsSinceEpoch ~/ 1000, Endian.little);
```

## 2. ACK frame 0xA6 (answer to every command)

| Offset | Size | Meaning |
|---|---|---|
| 0 | 1 | `0xA6` |
| 1 | 1 | set sequence |
| 2 | 1 | command id you sent |
| 3 | 1 | result code |
| 4..19 | 16 | command-specific data |

| Result | Meaning | Suggested UI text |
|---|---|---|
| 0 | OK | |
| 1 | bad length | "Command error" |
| 2 | bad field id | "Not available on this battery" |
| 3 | value out of range | "Value out of range" |
| 4 | save failed | "Battery could not save the setting" |
| 5 | unknown command | "Not supported by this firmware" |
| 6 | field not writable on this build | "Not available on this battery" |
| 7 | battery not idle (or nothing pending) | "Battery must be idle to change settings" |

## 3. Commands

| Id | Bytes (hex) | What it does | Reply |
|---|---|---|---|
| 0x10 | `10 00 00 00` | Read protection thresholds | ACK, then `0xA4`, `0xA5` |
| 0x11 | `11 id lo hi` | Set one threshold (idle only, save flow, section 10) | ACK |
| 0x12 | `12 00 00 00` | Thresholds back to defaults (idle only, save flow, section 10) | ACK |
| 0x13 | `13` + uint64 Unix seconds | Set the clock (UTC) | ACK, bytes 4..11 = clock |
| 0x14 | `14 00 00 00` | Read the clock | ACK, bytes 4..11 = clock (0 = not set) |
| 0x15 | `15 01 00 00` on, `15 00 00 00` off | Battery SOC display on / off | ACK |
| 0x16 | `16 FF 00 00` summary, `16 age 00 00` one record | Fault log (section 7) | ACK (summary), then `0xAC` frames |
| 0x17 | `17 00 00 00` | Device info | ACK with info, then `0xAD` |
| 0x18 | `18 00 00 00` saved, `18 01 00 00` pending, `18 FF 00 00` status only | Read the configuration | ACK with status, then 10 × `0xAE` (none for `FF`) |
| 0x19 | `19 field index len data...` | Change one configuration field (pending) | ACK |
| 0x1A | `1A 01 00 00` save, `1A 00 00 00` cancel | Save or cancel the pending configuration | ACK |
| 0x1B | `1B 01 00 00` allow, `1B 00 00 00` stop | Allow / stop charging. Protection can still stop it | ACK |
| 0x1C | `1C 41 52 4D` ("ARM"), then `1C 52 53 54` ("RST") | Reset the cycle counter: after ARM the user holds the button 3 s within 12 s, then send RST | ACK (RST answers 7 without the hold) |
| 0x1D | `1D 01 00 00` start, `1D 00 00 00` stop | Find my battery, 10 s (protocol 7) | ACK |

### ACK data for 0x17 (device info)

| Offset | Size | Meaning |
|---|---|---|
| 4, 5, 6 | 1 each | firmware major, minor, patch |
| 7 | 1 | protocol version (6..9) |
| 10 | 2 | cell map: bit n = cell channel n used (14 cells = `0xCFFF`) |
| other | | diagnostics |

### ACK data for 0x16 (fault log summary)

| Offset | Size | Meaning |
|---|---|---|
| 4 | 4 | newest record number |
| 8 | 1 | records stored |
| 9 | 1 | log depth (125 on protocol 9, 100 before) |
| 15 | 1 | status: bit1 last save failed, bit2 a fault waits for the clock (send `0x13`) |
| 16 | 4 | fault bits waiting to be saved |
| other | | diagnostics |

### ACK data for 0x18 (configuration status)

| Offset | Size | Meaning |
|---|---|---|
| 4 | 1 | edit state: 0 idle, 1 editing, 2 waiting for the button hold / save |
| 5 | 1 | last result: 0 none, 1 saved, 2 not confirmed in time, 3 cancelled, 4 save failed, 5 refused (invalid values) |
| 7 | 1 | seconds left to confirm |
| 14 | 2 | record size (156) |
| 16 | 1 | number of `0xAE` parts (10) |
| 18 | 1 | 1 = current calibration available (current build) |
| 19 | 1 | record version (4 current build, 3 voltage build) |

## 4. Frames sent on their own

About every 1.7 s: `0xA1`, `0xA2`, `0xA3`, `0xAF`, `0xA7`. Slower, in between: `0xA8`, `0xA9`, `0xAA`, `0xAB`, `0xB1`, `0xB3`, `0xB4`. Ignore frame types you don't know.

### 0xA1 cells 1..8 and pack voltage

| Offset | Type | Meaning |
|---|---|---|
| 2..17 | 8 × uint16 | cells 1..8, mV (0 = not measured) |
| 18 | uint16 | pack voltage, 10 mV |

### 0xA2 cells 9..14

| Offset | Type | Meaning |
|---|---|---|
| 2..13 | 6 × uint16 | cells 9..14, mV |
| 14 | int16 | board temperature, 0.1 °C |

### 0xAF cell summary

| Offset | Type | Meaning |
|---|---|---|
| 2 | int16 | highest cell, mV |
| 4 | int16 | lowest cell, mV |
| 6 | uint16 | difference, mV |
| 8 | uint32 | sum of cells, mV |
| 16 | uint8 | bit0 valid, bit2 corrected for charger lead (protocol 7) |

### 0xA7 pack current

| Offset | Type | Meaning |
|---|---|---|
| 14 | int16 | pack current, 10 mA, + charging, − discharging; `-32768` = not measured yet |

Current in A = value / 100.

### 0xA9 SOC and battery state

| Offset | Type | Meaning |
|---|---|---|
| 2 | uint8 | SOC, % |
| 4 | uint8 | battery state (table below) |
| 5 | uint8 | 1 = SOC valid, 0 = still calculating |
| 16 | uint32 | usage time, s |

| State | Show as |
|---|---|
| 0 | Idle |
| 2 | Discharging |
| 3 | Charging |
| 5 | Saving settings |
| 6 | Firmware update |
| 11 | Sleep |
| 12 | Storage (lowering cells to storage voltage) |

### 0xAA temperatures

| Offset | Type | Meaning |
|---|---|---|
| 2..13 | 6 × int16 | sensors 1..6, 0.1 °C. ≤ −45.0 °C = open, ≥ 140.0 °C = shorted |
| 14 | uint8 | bit n = sensor n+1 measured (0 = not yet; `0x3F` all six on protocol 8) |

Sensor names, in order: TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG.

### 0xAB faults

| Offset | Type | Meaning |
|---|---|---|
| 2 | uint32 | active faults |
| 6 | uint32 | faults seen since power-up |
| 18 | uint16 | newest fault log record number (low 16 bits); when it changes, refresh the fault log |

| Bit | Fault (UI text) |
|---|---|
| 0 | Cell overvoltage |
| 1 | Cell undervoltage |
| 2 | Charge overcurrent |
| 3 | Discharge overcurrent |
| 8 | Board over-temperature |
| 9 | Monitor watchdog |
| 10 | Monitor reference fault |
| 11 | Monitor supply fault |
| 12 | Temperature protection |
| 13 | Cell wire open |
| 14, 15 | status, not a fault: don't show |
| 28 | Permanent failure |
| 31 | Monitor communication restarted |

### 0xB3 charging switch

| Offset | Type | Meaning |
|---|---|---|
| 9 | uint8 | charging: 1 allowed, 0 stopped |
| 10 | uint8 | why charging is stopped (protocol 8), 0 = not stopped: bit0 cell overvoltage, bit1 charge overcurrent, bit2 too hot to charge, bit3 too cold to charge, bit4 stopped by the app (`1B 00`) |
| 11 | uint8 | sensors open: bit n = sensor n+1 (protocol 8) |
| 12 | uint8 | sensors shorted, same bits (protocol 8) |
| 13 | uint8 | sensors too hot to charge, same bits (protocol 8) |
| 14 | uint8 | sensors too cold to charge, same bits (protocol 8) |

An open or shorted sensor never stops charging; show it as a sensor warning.

### 0xB1 cycles

| Offset | Type | Meaning |
|---|---|---|
| 2 | float32 | cycle count |

### Diagnostic frames (the app may ignore them)

`0xA3`, `0xA8`, `0xAD` (after `0x17`), `0xB4`, and the bytes of the frames above that are not listed.

## 5. Protection thresholds (0x10, 0x11, 0x12)

Read: `10 00 00 00`. Then `0xA4` carries ids 0..8 at offsets 2, 4, … 18 and `0xA5` ids 9..17 at offsets 2, 4, … 18 (voltage build: 9..11 only). Each value is 2 bytes.

Write: `11 id lo hi` (signed values as their 16-bit pattern), then the save flow (section 10). Result 3 = the value breaks a rule with the other values.

Example: overvoltage trip 4.30 V (4300 = `0x10CC`): `11 00 CC 10`.

| Id | Label | Unit | Allowed | Default |
|---|---|---|---|---|
| 0 | Overvoltage trip | mV | 4100..4400 | 4250 |
| 1 | Overvoltage recovery | mV | below trip, at most 1012 below | 4210 |
| 2 | Undervoltage trip | mV | 2500..3200 | 2800 |
| 3 | Undervoltage recovery | mV | above trip, at most 1012 above | 3000 |
| 4 | Overvoltage delay | ms | 10..6700 | 6700 |
| 5 | Undervoltage delay | ms | 10..6700 | 6700 |
| 6 | Full charge voltage | mV | above undervoltage recovery, at most overvoltage trip | 4200 |
| 7 | Over-temperature trip | 0.1 °C, signed | 450..850 | 600 |
| 8 | Over-temperature recovery | 0.1 °C, signed | 350..(trip − 1) | 550 |
| 9 | Under-temperature trip | 0.1 °C, signed | −200..100 | 0 |
| 10 | Under-temperature recovery | 0.1 °C, signed | above trip, at most 150 | 50 |
| 11 | Cell map | bit mask | bits 0, 1, 15 set, at least 3 cells | `0xCFFF` (14 cells) |
| 12 | Charge overcurrent (current build) | 10 mA | 500..32700 | 3500 (35 A) |
| 13 | Charge overcurrent delay (current build) | ms | 3..419 | 419 |
| 14 | Discharge overcurrent 1 (current build) | 10 mA | 500..32700 | 11000 (110 A) |
| 15 | Discharge overcurrent 1 delay (current build) | ms | 3..419 | 419 |
| 16 | Discharge overcurrent 2 (current build) | 10 mA | 500..32700, at least id 14 | 16500 (165 A) |
| 17 | Discharge overcurrent 2 delay (current build) | ms | 3..419, at most id 15 | 7 |

## 6. Configuration (0x18, 0x19, 0x1A)

### Read

1. Send `18 00 00 00` (saved values) or `18 01 00 00` (pending copy while editing).
2. The ACK carries the status (section 3).
3. Then 10 frames `0xAE`: byte 2 = 0 saved / 1 pending, byte 3 = part 0..9, bytes 4..19 = 16 bytes of the record. Join the parts in order and keep the first 156 bytes.

### Record layout (156 bytes)

| Offset | Field id | Label | Type | Unit | Allowed |
|---|---|---|---|---|---|
| 0 | 3 | Max charge current | uint32 | mA | 1..60000 |
| 4 | 4 | Max discharge current | uint32 | mA | 1..160000 |
| 8 | 10 | Auto storage after | uint32 | minutes, 0 = off | 0..525600 |
| 12 | 19 | Calibration: meter current | int32 | mA | ≥ 1 (current build) |
| 16 | 20 | Calibration: battery current | int32 | mA | ≥ 1 (current build) |
| 20 | 2 | Capacity | uint16 | mAh | 500..60000 |
| 22 | 5 | Balance start difference | uint16 | mV | 10..500 |
| 24 | 6 | Balance stop difference | uint16 | mV | 0..500, below start |
| 26 | 7 | Balance margin | uint16 | mV | 0..200 |
| 28 | 8 | Balance minimum cell | uint16 | mV | 3000..4200 |
| 30 | 9 | Storage voltage | uint16 | mV per cell | 3400..4000, above undervoltage trip |
| 32 | 11 | Level 1 landing | uint16 | pack, 0.1 V | 0..1000 |
| 34 | 12 | Level 2 landing | uint16 | pack, 0.1 V | 0..1000 |
| 36 | 16 | Cell offset [14] | 14 × int16 | mV (index 0..13) | −10..10 |
| 64 | 17 | Pack offset | int16 | mV | −10..10 |
| 66 | 18 | Shunt | uint16 | 0.1 µΩ | 100..10000 (current build) |
| 68 | 21 | Sensor nominal resistance [6] | 6 × uint16 | Ω at 25 °C (index 0..5) | 1000..50000 |
| 80 | 24 | Cell internal resistance | uint16 | mΩ | 0..65535 |
| 82 | 22 | Sensor offset [6] | 6 × int8 | °C (index 0..5) | −20..20 |
| 88 | 23 | Sensors fitted | uint8 | bit n = sensor n+1 | 0..63 |
| 89 | 1 | Cell count | uint8 | cells | 1..16 |
| 90 | 0 | Chemistry | text, 11 bytes | e.g. `LiPo` | up to 10 characters |
| 101 | 13 | Device name | text, 21 bytes | must start with `Vouwl` | up to 20 characters |
| 122 | 14 | Battery ID | text, 14 bytes | | up to 13 characters |
| 136 | 15 | Password | text, 11 bytes | not writable, reads as 0 | |
| 147 | 25 | Active balance start | uint8 | mV | 1..255, above active stop |
| 148 | 26 | Active balance stop | uint8 | mV | 1..255, above passive stop |
| 149 | 27 | Passive balance stop | uint8 | mV | 1..255 |
| 150 | 28 | Protection recovery time | uint16 | ms (1 s steps) | 0..65000 |
| 152 | 29 | Over-temperature delay | uint16 | ms (1 s steps) | 0..65000 |
| 154 | – | reserved | 2 bytes | | |

Text fields end with a 0 byte.

### Write

1. Send each changed field with `0x19`:
   - Numbers: `19 field index len value...`. `index` = array element (0 for single values), `len` = 1, 2 or 4.
   - Text: `19 field offset len chars...`, at most 16 characters per command. Offset 0 clears the old text. For longer text send a second command with offset 16.
   - Each ACK says whether that value was accepted.
2. Save: `1A 01 00 00`, then the save flow (section 10). Result 3 = the values together break a rule: fix a field and save again, or cancel with `1A 00 00 00`.
3. After "Saved", read the configuration again (`18 00 00 00`).

An edit with no command for 60 s is dropped. Disconnecting drops it too.

Examples:
- Capacity 30000 mAh (`0x7530`): `19 02 00 02 30 75`, then `1A 01 00 00`.
- Cell 4 offset −3 mV (index 3): `19 10 03 02 FD FF`.
- Device name "VouwlPack1": `19 0D 00 0A 56 6F 75 77 6C 50 61 63 6B 31`.

### Current calibration screen (current build only)

1. Ask the user for a steady current of at least 2 A and a clamp meter on the pack lead.
2. Average the `0xA7` pack current over about 8 s, in mA without sign: `batteryMa`.
3. The user enters the clamp meter reading in mA, without sign: `meterMa`.
4. Check `batteryMa / meterMa` is between 0.25 and 4, else show "Readings too far apart".
5. Send field 19 = `meterMa` and field 20 = `batteryMa` (int32), then `1A 01 00 00` and the save flow.

Example: meter 40.6 A, battery 22.74 A: `19 13 00 04 98 9E 00 00`, `19 14 00 04 D4 58 00 00`, `1A 01 00 00`.

## 7. Fault log (0x16)

1. After connecting, set the clock (`0x13`). Faults are not saved while the clock is unset.
2. `16 FF 00 00`: summary in the ACK (records stored, depth, status).
3. For each age from 0 (newest) to records stored − 1: send `16 age 00 00` and collect the `0xAC` frames:

| Offset | Meaning |
|---|---|
| 2 | age |
| 3 | protocol 9: `0x50` + part (`0x50`..`0x54`, 5 frames); protocol 6..8: part `0`..`2` (3 frames); `0x80` = no record at this age (one frame only) |
| 4..19 | 16 bytes of the record |

4. Join the parts in order: 80 bytes (protocol 9) or 48 bytes (older). Check the CRC (CRC16-CCITT, init `0xFFFF`, poly `0x1021`): 80-byte record over bytes 0..77, stored at 78; 48-byte record over bytes 0..45, stored at 46. Skip records that fail.
5. In an 80-byte record, byte 77 bits 7..4 = format: **2** = full record (first table); **1** = older record: bytes 0..47 are the 48-byte record (second table).

Refresh the list when `0xAB` bytes 18..19 change.

### Full record (format 2, 80 bytes)

| Offset | Type | Meaning |
|---|---|---|
| 0 | uint32 | record number |
| 4 | uint32 | time of the fault, Unix seconds (UTC) |
| 8 | uint32 | faults that caused this record (fault bits, section 4) |
| 12 | uint32 | all faults active at that moment |
| 16 | 16 × uint16 | cell channels 1..16, mV; `0xFFFF` = no cell on that channel (skip it; the rest are the cells in order) |
| 48 | 6 × int16 | sensors 1..6, 0.1 °C (≤ −45.0 open, ≥ 140.0 shorted); valid if byte 77 bit3 = 1 |
| 60 | int16 | pack current, 10 mA, + charging; `-32768` = unknown |
| 62 | uint16 | pack voltage, 10 mV |
| 68 | int16 | board temperature, 0.1 °C |
| 76 | uint8 | number of further faults added to this record |
| 77 | uint8 | bits 7..4 format (2); bit0 cells and voltage valid; bit3 temperatures valid |
| 78 | uint16 | CRC |
| other | | diagnostics |

### Older record (format 1, and protocol 6..8; 48 bytes)

| Offset | Type | Meaning |
|---|---|---|
| 0 | uint32 | record number |
| 4 | uint32 | time, Unix seconds (0 = clock was not set: show "time unknown") |
| 12 | uint32 | faults that caused this record |
| 16 | uint32 | all faults active at that moment |
| 24 | uint16 | lowest cell, mV |
| 26 | uint16 | highest cell, mV |
| 28 | uint16 | pack voltage, 10 mV |
| 30 | int16 | board temperature, 0.1 °C |
| 32 | int16 | lowest sensor temperature, 0.1 °C |
| 34 | int16 | highest sensor temperature, 0.1 °C |
| 43 | uint8 | number of further faults added |
| 46 | uint16 | CRC |
| other | | diagnostics |

## 8. Advertising data (before connecting)

Manufacturer data, company id `0xFFFF`. 17 bytes (format 3) or 16 bytes (format 2, no byte 16).

| Offset | Type | Meaning |
|---|---|---|
| 0 | uint8 | format (3; 2 on older firmware) |
| 1 | uint8 | bits 0..3 battery state (section 4 table, 15 = unknown), bit4 fault active, bit5 display on, bit6 monitor fault, bit7 values valid |
| 2 | uint8 | SOC % (`0xFF` = unknown) |
| 3 | uint16 | pack voltage, 10 mV |
| 5 | int16 | pack current, 10 mA, + charging (`0x8000` = unknown) |
| 7 | int8 | coldest sensor, °C (`0x80` = unknown) |
| 8 | int8 | hottest sensor, °C (`0x80` = unknown) |
| 9 | uint16 | lowest cell, mV |
| 11 | uint16 | highest cell, mV |
| 13 | uint16 | fault bits (low 16 bits of section 4) |
| 15 | uint8 | diagnostics |
| 16 | uint8 | build: 1 voltage, 2 current (format 3 only) |

A sleeping battery advertises slower (about every 1.3 s) but can still be connected.

## 9. Battery behaviour the UI should reflect

- **Charging switch** (`0x1B`): the app's choice is not kept after the battery restarts (it starts as "allowed"). The battery stops charging by itself on cell overvoltage, charge overcurrent, too hot or too cold, and resumes by itself. Show the reason from `0xB3` byte 10.
- **Sleep**: after 2 minutes idle with no phone connected. Connecting wakes it (and starts a find, command `0x1D`).
- **Storage** (state 12): after the "Auto storage after" time, the battery slowly lowers its cells to the storage voltage. Settings are refused in Storage. It leaves Storage when charged or discharged, when done, when "Auto storage after" is set to 0, or when the button is held 10 s.
- **Balancing**: only while idle or in Storage; it does not show in the pack current.

## 10. Save flow for settings (thresholds and configuration)

Protocol 7 and later. The button hold is needed on protocol 8 and later.

1. Check battery state = 0 (`0xA9` byte 4).
2. Send the write (`11 id lo hi`, `12 00 00 00`, or `19 ...` fields then `1A 01 00 00`) and wait for the ACK.
   - Result 7: not idle; stop and tell the user.
   - Result 2 / 3 / 6: bad field / value out of range / not on this build; stop and show it.
3. Result 0: on protocol ≥ 8 show **"Hold the button on the battery for 3 seconds"** with a 12 s countdown. On protocol 7 show "Saving…".
4. Poll once a second for up to 12 s:
   - configuration: `18 FF 00 00`; ACK byte 4 = 2 still waiting (byte 7 = seconds left); byte 4 = 0 and byte 5 = 1 saved, 2 not confirmed in time, 3 cancelled, 4 save failed;
   - thresholds: `10 00 00 00` and compare the value in `0xA4` / `0xA5`.
5. Saved: show "Saved". Not saved after 12 s: "Not saved: the button was not held. Try again."
