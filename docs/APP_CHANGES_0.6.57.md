# App changes for firmware 0.6.56 and 0.6.57 (protocol 11)

For the Flutter developer. Full details: [BLE_APP_COMMANDS.md](BLE_APP_COMMANDS.md). The same app works with the voltage and the current build, 12S and 14S: nothing here depends on the build.

**Tell the firmware versions apart** with command `0x17`: ACK byte `[7]` is the protocol. `11` or more = everything below. `10` or less = the old behaviour; keep the old decoder if boards with old firmware stay in use.

All numbers are little endian.

## Must change (the app shows wrong data otherwise)

| # | Change | Where |
|---|---|---|
| 1 | **Advertising byte 16:** the algorithm is now `byte16 & 0x7F` (`1` voltage, `2` current). Bit `7` is `wkButtonFlag` | Scanner |
| 2 | **Fault names:** use the new bitmap | Live, faults, scanner |
| 3 | **Fault log:** new 48-byte record, one fault each, up to 420 records | Fault log |
| 4 | **Scan and connect timeout 30 s:** in Sleep the board advertises only every 5 s | Scanner, connect |

## New features to add

| # | Feature | Command |
|---|---|---|
| 5 | Button flag from the advertising | none |
| 6 | Buzzer on/off switch | `24 01 00 00` / `24 00 00 00` |
| 7 | Shutdown voltage in the protection settings | `11 18 <lo> <hi>` |
| 8 | Peripheral faults in their own list | none |
| 9 | **Detect and recovery times for OT and UT (0.6.57)** in the protection settings | `11 19..1C <s> 00` |

---

## 1 and 5. Advertising byte 16

```dart
final buildMode = payload[16] & 0x7F;            // 1 voltage, 2 current
final wkButtonFlag = (payload[16] & 0x80) != 0;  // SW1 held, or pressed in the last 5 s
```

There is no advertising while the app is connected, so the flag is only seen in the scan list.

## 2 and 8. Fault bitmap (frozen)

Used in `0xAB` (`[2..5]` active now, `[6..9]` seen since start) and in advertising `[13..14]` (bits 0 to 15 only).

```dart
const bmsFaults = <int, String>{
  0: 'Cell overvoltage',
  1: 'Cell undervoltage',
  2: 'Charge overcurrent',
  3: 'Discharge overcurrent',
  4: 'Pack overvoltage',
  5: 'Pack undervoltage',
  6: 'Current sensor fault',        // new
  7: 'Undertemperature',            // new
  8: 'AFE chip overtemperature',
  9: 'Thermistor open or shorted',  // new
  12: 'Overtemperature',            // was: thermistor protection
  13: 'Open cell wire',
};
const peripheralFaults = <int, String>{
  24: 'AFE read error, retrying',   // new
  25: 'I2C restarted',              // new
  26: 'BLE send error',             // new
  27: 'Storage error',              // new
  28: 'AFE internal failure',
  31: 'AFE communication lost',
};
```

- Bits 14 (AFE sealed) and 15 (AFE power-on reset) are status, not faults.
- Remove the old names of bits 9, 10 and 11 (watchdog, VREF, VSS).
- Show peripheral faults as active faults only. They are never in the fault log.
- The fault flag in advertising byte 1 (bit 4) now means a BMS fault only.

## 3. Fault log

**Warn users to read out the old log before they update.** Records of older firmware are not shown after it.

### Read

1. Send `16 FF 00 00`. In the ACK (`0xA6`), byte `[9]` = `255` means the new format. The number of records is the `uint16` in **`[12..13]`** (not byte `[8]`).
2. For `age` = `0` (newest) to `count - 1`:
   - `age` up to 254: `16 <age> 00 00`
   - `age` from 255: `16 <age & 0xFF> <age >> 8> 01`
3. Each record comes as **3** `0xAC` frames (before: 6). `frame[3]` is `0x30`, `0x31`, `0x32`; take `frame[4..19]`. `0x80` = no record.
4. When `0xAB[18..19]` changes, read as many new records as the number grew by. Two faults at the same time are two records.

The counts for "merged" records no longer exist.

### Decode

```dart
class FaultRecord {
  final int seq, cycle, faultBit, packState;
  final DateTime start;
  final DateTime? cleared;       // null: still active, or not recorded
  final List<int> cellsMv;       // voltage faults, open cell wire
  final int? currentMa;          // current faults
  final List<double?> tempsC;    // temperature faults, NTC1..NTC6
  final double? afeTempC;        // AFE chip overtemperature
  FaultRecord(this.seq, this.cycle, this.faultBit, this.packState, this.start, this.cleared,
      {this.cellsMv = const [], this.currentMa, this.tempsC = const [], this.afeTempC});
}

int crc16(Uint8List data, int length) {
  var crc = 0xFFFF;
  for (var i = 0; i < length; i++) {
    crc ^= data[i] << 8;
    for (var b = 0; b < 8; b++) {
      crc = (crc & 0x8000) != 0 ? ((crc << 1) ^ 0x1021) & 0xFFFF : (crc << 1) & 0xFFFF;
    }
  }
  return crc;
}

FaultRecord? decodeFaultRecord(Uint8List raw) {           // the 48 bytes of the three frames
  final d = ByteData.sublistView(raw);
  if (raw.length != 48 || raw[11] >> 4 != 5) return null; // not this format
  if (crc16(raw, 46) != d.getUint16(46, Endian.little)) return null;
  DateTime at(int s) => DateTime.fromMillisecondsSinceEpoch(s * 1000, isUtc: true).toLocal();
  final fault = raw[10];                                  // bit NUMBER, not a mask
  final clear = d.getUint32(40, Endian.little);
  var cells = <int>[];
  int? current;
  var temps = <double?>[];
  double? afe;
  double? temp(int offset) {
    final v = d.getInt16(offset, Endian.little);
    return v == -32768 ? null : v / 10;                   // <= -45.0 open, >= 140.0 shorted
  }

  switch (fault) {
    case 2: case 3: case 6:
      final v = d.getInt32(12, Endian.little);
      current = v == -2147483648 ? null : v;              // + charging, - discharging
      break;
    case 7: case 12:
      temps = [for (var i = 0; i < 6; i++) temp(12 + 2 * i)];
      break;
    case 8:
      afe = temp(12);
      break;
    default:                                              // 0, 1, 4, 5, 13
      for (var i = 0; i < 14; i++) {
        final mv = d.getUint16(12 + 2 * i, Endian.little);
        if (mv != 0xFFFF) cells.add(mv);                  // 0xFFFF: the pack has no such cell
      }
  }
  return FaultRecord(d.getUint32(0, Endian.little), d.getUint16(8, Endian.little), fault, raw[11] & 0x0F,
      at(d.getUint32(4, Endian.little)), clear == 0 ? null : at(clear),
      cellsMv: cells, currentMa: current, tempsC: temps, afeTempC: afe);
}
```

Pack state: `0` Standby, `2` Discharge, `3` Charge, `11` Sleep, `12` Storage, `15` unknown.

### Show

Date and time, charge cycle, fault, pack state, cleared at (and how long it lasted), and only the readings of that fault. The clear time is added later to the **same** record: read records without one again after each connection.

Test record (cell overvoltage, seq 1, cycle 57, Charge, cells 4401 and 4210 mV, 60 s long):

```
01 00 00 00 E0 B3 4D 69 39 00 00 53 31 11 72 10
FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF
FF FF FF FF FF FF FF FF 1C B4 4D 69 00 00 8A 62
```

## 4. Slower advertising in Sleep

5 s instead of 1.3 s. Scan for at least 15 to 20 s before saying "not found", mark a board as gone only after 30 s, and use a connect timeout of 30 s. Pressing SW1 wakes the board: then it advertises every 100 ms.

## 6. Buzzer switch

- Off `24 00 00 00`, on `24 01 00 00`. ACK `0` = done, `5` = older firmware (hide the switch).
- State: frame `0xB3`, byte `[16]`: `1` on, `2` off, `0` older firmware.
- Off silences faults, warnings **and** Find My Battery. The board switches it on again after a restart.

## 7. Shutdown voltage

- Protection field **ID 24**, `uint16` in mV: `0` = off (default), or `2000` up to 50 mV under the cell undervoltage trip. ACK `3` = outside that range.
- Read: `0x10`, then frame `0xB5` bytes `[14..15]`.
- Write as any other limit: `11 18 <lo> <hi>` in Standby, then hold SW1 for 3 s. 2500 mV: `11 18 C4 09`.
- If the undervoltage trip is lowered later, the shutdown voltage has to be lowered first.
- **Warn the user:** below this voltage the board switches itself off and disappears from BLE until it is woken by hardware. The 14S board goes to Sleep instead.

## 9. Detect and recovery times for over- and undertemperature (firmware 0.6.57)

| ID | Setting | Write | Read: frame `0xB5` byte |
|---|---|---|---|
| 25 | Overtemperature detect time | `11 19 <s> 00` | `[16]` |
| 26 | Overtemperature recovery time | `11 1A <s> 00` | `[17]` |
| 27 | Undertemperature detect time | `11 1B <s> 00` | `[18]` |
| 28 | Undertemperature recovery time | `11 1C <s> 00` | `[19]` |

- Whole **seconds, 1 to 250**, default 10. ACK `3` = outside that range. In Standby, then hold SW1 for 3 s, as any other limit.
- Written as `uint16`, but read as **one byte each**. All four `0` = older firmware: hide the settings.
- The recovery *temperatures* stay IDs 8 and 10.
- **Configuration field 29 (`otDelayMs`)** was the one delay for all of this. It is now only the delay of the "thermistor open or shorted" fault: rename it in the app.
- After the update a board starts with its old field 29 value in all four.

## No change needed

Clock sync `0x13`, configuration `0x18`/`0x19`/`0x1A` (take the record size from ACK `[14..15]` and the number of frames from `[16]`: now 172 bytes in 11), password reset `0x12`, live cell and status frames, Find My Battery `0x1D`, storage mode, current calibration `0x23`, firmware update. All BMS faults that existed before keep their bit numbers.

## Behaviour of the board the app may explain

- A BMS fault keeps the board awake with the buzzer beeping every 500 ms (warnings every 2 s).
- Charging is stopped by bits 0, 2, 4, 7, 12, and by 13 only while charging. Peripheral faults, the current sensor and an open or shorted thermistor do not stop it (`0xB3[10]` says why it is stopped).
