# BMS Production BLE Communication Specification (Protocol 10)

This is the complete, authoritative specification for communicating with **IBIS**, **Falcon**, and **Merlin** BMS packs over Bluetooth Low Energy (BLE) — covering **Advertising Data**, **Live Streamed Telemetry**, **All Commands (`0x10`–`0x1D`)**, **Fault Logs**, **Protection Thresholds**, **Device Configuration**, **Current Calibration**, **OAD**, and **What the Mobile App Must Parse & Display**.

> All multi-byte numbers are **little endian**. All byte offsets start at `0`.

---

## 1. Production vs. Testing / Branch Differences

The same mobile application supports both hardware build families (`VWL_Curr_1` and `VWL_Vtg_1`) and all three product lines (`IBIS`, `Falcon`, `Merlin`) using this single protocol (`Protocol 10`).

| Area | Production Firmware (`VWL_Curr_1` / `VWL_Vtg_1`) | Bench / Test Build Overrides (NOT in default Production) |
|---|---|---|
| **Protocol version (`0x17` ACK `[7]`)** | `11` | `10`: firmware up to 0.6.55 (old fault map and 96-byte fault records). Earlier firmware reported `6`–`9` (no `0xB5` Pack OV/UV or Format 4 Product ID). |
| **Algorithm in use (Adv `[16]`)** | Fixed by the firmware build: `1` = voltage, `2` = current: coulomb counting, overcurrent limits (threshold IDs `12..17`), calibration. Config field `39` `buildMode` reports the same number. | Two firmware files, one for each (since 0.6.58). |
| **Product ID (Adv `[17]`)** | `1` = `IBIS`, `2` = `Falcon`, `3` = `Merlin` (selected at compile time via `BMS_PRODUCT_ID`) | Older Format 3 (`17` B) omitted `[17]`; Format 2 (`16` B) omitted `[16..17]`. |
| **Threshold & Config confirmation (`0x11`, `0x12`, `0x1A 01`)** | **`BMS_CFG_REQUIRE_SW1_CONFIRM = 1` (Default):** Accepted only in Standby (`batteryState == 0`, not Storage). After `0x11`, `0x12`, or `0x1A 01`, the user must **hold physical button `SW1` for 3 s within 12 s** while in Standby to save to NVM and apply. | No-button test builds compiled with `BMS_CFG_REQUIRE_SW1_CONFIRM = 0` confirm automatically ~1 s after staging in Standby without holding `SW1`. |
| **Current calibration (Config fields `18..20`, command `0x23`)** | Writable when `0x18` ACK `[18] = 1`. The current is measured only by the current build (`buildMode` reads `2`). | The stored calibration stays in use when calibration is compiled out. |
| **OAD safety & version gates (`0xFFC0`)** | **`OAD_ENFORCE_BMS_SAFETY_GATE = 1`:** Requires Standby (`0`), Sleep (`11`), or Storage (`12`), `SOC >= 30%`, and zero active AFE faults (if AFE samples are valid).<br>**`OAD_ENFORCE_VERSION_GATE = 1`:** Rejects same-version or older image versions. | Engineering OAD test builds compiled with those gates set to `0` accept OAD in any pack state/SOC/version. |
| **Bench test commands (`0x1E 01`, `0x1E 02`)** | Present while `BMS_SW1_TEST_CMD_ENABLED` is `1` (Section 7); otherwise ACK `5`. | — |

---

## 2. BLE Advertising Data & Scan Response (Before Connecting)

The BMS uses legacy BLE advertising (31 of 31 max bytes) with a fixed public MAC address (no rotating RPA), updating its dynamic manufacturer payload while disconnected and refreshing immediately on disconnect:
- **Awake:** `100 ms` advertising interval; payload refreshes at most every `2 s` when values change.
- **Sleep (state `11`):** **`5 s`** advertising interval (firmware 0.6.56; `1285 ms` before); payload refreshes at most every `5 s`. Board remains connectable in Sleep, but a phone may need **15 s or more** to find it and to connect: scan and connect with a timeout of 30 s.
- **A press of `SW1`** is sent at once (`wkButtonFlag`, payload byte `16` bit `7`) and wakes the board to `100 ms`.

### 2.1 Primary Advertising Packet (`31 bytes`)

| Packet Byte | Length | Meaning | Exact Bytes / Encoding |
|---|---|---|---|
| `0..2` | 3 | Flags AD | `02 01 06` (`LE General Discoverable`, `BR/EDR Not Supported`) |
| `3..6` | 4 | 16-bit Service UUID AD | `03 02 F0 FF` (Incomplete list containing `0xFFF0`) |
| `7..8` | 2 | Manufacturer AD header | `17 FF` (Length `23` = 2-byte Company ID + `20`-byte payload, Type `0xFF`) |
| `9..10` | 2 | Company ID | `FF FF` (`0xFFFF`, development/custom company ID) |
| `11..30` | 20 | **BMS Summary Payload** | Format 5 little-endian payload (offsets `0..19` below) |

### 2.2 Manufacturer Summary Payload (`20 bytes` in Format 5)

The mobile app should locate the manufacturer record for company ID `0xFFFF`. It can accept lengths `20` (Format 5), `18` (Format 4, no `[18..19]`), `17` (Format 3, no `[17..19]`), or `16` (Format 2, no `[16..19]`).

| Payload Offset | Size & Type | Name | Encoding / Special Values | What to Display in Scan List |
|---|---|---|---|---|
| `0` | `uint8` | `formatVersion` | `5` (current), `4`, `3`, or `2` | Check `>= 2` before decoding |
| `1` | `uint8` | `statusFlags` | **Bits `3..0`:** `batteryState` (`0`=Standby, `2`=Discharge, `3`=Charge, `5`=ConfigConfirm, `6`=OAD, `11`=Sleep, `12`=Storage, `15`=Unknown)<br>**Bit `4` (`0x10`):** A BMS fault is active (any bit of mask `0x33FF`). Peripheral faults do not set it: see byte `15` and bit `6`<br>**Bit `5` (`0x20`):** `1` = REG2 / SOC display commanded ON<br>**Bit `6` (`0x40`):** `1` = AFE not currently measuring (engine not in RUN)<br>**Bit `7` (`0x80`):** `1` = measurement fields `[2..14]` are valid (`0` right at boot before first cycle) | State badge + `FAULT` warning badge if bit 4 = `1` |
| `2` | `uint8` | `socPercent` | `0..100` %, or `0xFF` (`255`) if estimator not ready yet | `"SOC 82%"` or `"SOC --"` if `0xFF` |
| `3..4` | `uint16` | `stack10mV` | Pack voltage: the AFE stack voltage (register `0x34`) in `10 mV` units (`V = raw / 100.0`) | `52.40 V` |
| `5..6` | `int16` | `packCurrent10mA` | Signed CC3 current in `10 mA` units (`+` charging, `-` discharging; `A = raw / 100.0`). **`0x8000` (`-32768`) = not measured** | `"+15.20 A"` / `"-42.10 A"` or `"--"` if `0x8000` |
| `7` | `int8` | `minNtcDegC` | Coldest valid thermistor in whole `°C` (`0x80` / `-128` = unknown) | Min temp `"24 °C"` |
| `8` | `int8` | `maxNtcDegC` | Hottest valid thermistor in whole `°C` (`0x80` / `-128` = unknown) | Max temp `"31 °C"` |
| `9..10` | `uint16` | `minCellMv` | Lowest active cell voltage in `mV` (`0` = none) | `"3742 mV"` |
| `11..12` | `uint16` | `maxCellMv` | Highest active cell voltage in `mV` (`0` = none) | `"3748 mV"` |
| `13..14` | `uint16` | `activeFaultsLow16` | **Active fault bitmap bits `0..15`** (the frozen map of Section 4.9: all BMS faults are in it) | Decode active fault names if non-zero |
| `15` | `uint8` | `periphFaults` | Same as frame `0xAA[15]` (bits `0..3` active, `4..7` latched) | Board health warning icon if non-zero |
| `16` | `uint8` | `buildVariant` + `wkButtonFlag` *(Format 3+)* | **Bit `7` (`0x80`) `wkButtonFlag`** (firmware 0.6.56): `1` = `SW1` is held or was pressed in the last 5 s. **Bits `6..0`** (`byte & 0x7F`): algorithm in use, set by config field 39 `buildMode`: `1` = voltage, `2` = current (coulomb counting; needs the shunt) | Tag `"Current Build"` / `"Voltage Build"` |
| `17` | `uint8` | `productId` *(Format 4+)* | **`1` = `IBIS`, `2` = `Falcon`, `3` = `Merlin`** | Product badge (`IBIS` / `Falcon` / `Merlin`) |
| `18..19` | `uint16` | `capacity10mAh` *(Format 5+)* | Configured pack capacity in `mAh / 10` (`uint16` little-endian; e.g., `22000 mAh` → `2200` = `0x98 0x08`, `30000 mAh` → `3000` = `0xB8 0x0B`) | `mAh = raw * 10` (e.g. `"22000 mAh"` / `"22.0 Ah"`) |

### 2.3 Scan Response Packet (`up to 31 bytes`)

- **Complete Local Name (`0x09`):** Configured `deviceName` (default `"VouwlBatt"`, always starts with `"Vouwl"`, `5..20` ASCII chars).
- **TX Power Level (`0x0A`):** `0 dBm`.
- **Slave Connection Interval Range (`0x12`):** Min `50 ms` (`40 × 1.25 ms`), Max `80 ms` (`64 × 1.25 ms`).

---

## 3. GATT Connection, Services & Command Rules

### 3.1 Custom BMS Telemetry & Control Service (`0xFFF0`)

| Item | UUID | Properties | Notes |
|---|---|---|---|
| **BMS Service** | `0000fff0-0000-1000-8000-00805f9b34fb` | Primary Service | Advertised in primary AD packet |
| **Command Characteristic** | `0000fff3-0000-1000-8000-00805f9b34fb` | Write with Response | Send commands (`4`, `9`, or `4 + len` bytes) |
| **Data Characteristic** | `0000fff4-0000-1000-8000-00805f9b34fb` | Notify | Always **20 bytes** per notification |

### 3.2 TI Dual-Image OAD Service (`0xFFC0`)

Used for BLE firmware updates (`IBIS_Trkr_Main_v2.bin`). Standard TI CC2340 MCUboot Dual-Image OAD profile (`0xFFC0` service; slot size `0x38000`). In production, starting OAD requires pack state Standby/Sleep/Storage, `SOC >= 30%`, zero active AFE faults, and a higher version than the running image.

### 3.3 Mandatory Connection & Command Rules

1. **One Central Only:** The BMS accepts 1 BLE connection at a time.
2. **Startup Sequence After Connect:**
   1. Discover services (`0xFFF0`) and **enable notifications (CCCD)** on `0xFFF4`. Live frames begin arriving immediately every `~100 ms`.
   2. Wait for or accept an ATT MTU (20-byte telemetry works on default MTU `23`; OAD uses larger MTU up to `255`).
   3. **Immediately send Clock Sync `0x13`** with current UTC Unix seconds so any fault logs can be committed to flash.
   4. Send `0x17` (Device Info), `0x10` (Read Thresholds), `0x18 00` (Read Live Config), and `0x16 FF` (Check Fault Log Summary).
3. **One Command at a Time:** Send one write to `0xFFF3`, wait for its `0xA6` ACK where `frame[2] == commandId` (plus any follow-up `0xA4/0xA5/0xB5`, `0xAD`, `0xAE`, or `0xAC` frames if applicable) **before** sending the next command. Writing while busy returns ATT error (`insufficient resources`).
4. **Exact Command Lengths:**
   - `0x13` (Clock Sync): **exact `9` bytes** (`0x13` + 8-byte `uint64`)
   - `0x19` (Stage Config Field): **exact `4 + dataLen` bytes** (`dataLen` `1..16`)
   - `0x12` (Reset Defaults): **exact `4 + passwordLen` bytes** (`passwordLen` `0..10`)
   - All other commands (`0x10`, `0x11`, `0x14`, `0x15`, `0x16`, `0x17`, `0x18`, `0x1A`, `0x1B`, `0x1C`, `0x1D`, `0x24`): **exact `4` bytes**.

### 3.4 Common Notification Header & ACK (`0xA6`) Format

Every 20-byte frame on `0xFFF4` starts with:
- `byte[0]`: **Frame Type** (`0xA1`–`0xB5`)
- `byte[1]`: **Set Sequence** (`0..255` wrapping counter; shares the same number across `0xA1`, `0xA2`, `0xA3`, `0xAF` of one reading set, or across multi-frame responses to a command)

**`0xA6` Command ACK Frame:**

| Offset | Type | Meaning |
|---|---|---|
| `0` | `uint8` | `0xA6` |
| `1` | `uint8` | Sequence ID (matches any multi-frame pages that immediately follow, e.g., `0xA4/A5/B5` or `0xAE`) |
| `2` | `uint8` | Command ID echoed (`0x10`–`0x1D`) |
| `3` | `uint8` | **Result Code:** `0`=OK, `1`=Bad length, `2`=Bad field ID, `3`=Out of range/validation failed, `4`=NVM write failed, `5`=Unknown command, `6`=Disabled in this build, `7`=Wrong state (not in Standby / SW1 not held / confirmation already waiting) |
| `4..19` | 16 B | Command-specific ACK payload (documented per command in Section 5) |

---

## 4. Live Streamed Telemetry Frames (`0xFFF4`, No Command Needed)

Once notifications on `0xFFF4` are enabled, the BMS streams frames at `~10` frames/sec (`100 ms`):
- **Regular Set (every ~1.7 s):** `0xA1` -> `0xA2` -> `0xA3` -> `0xAF` -> `0xA7`
- **Slow Diagnostic Cycle (inserted after every 4 health frames):** `0xA8` -> `0xA9` -> `0xAA` -> `0xAB` -> `0xB1` -> `0xB3` -> `0xB4`

> Always ignore offsets marked **"Unused / ignore"** — the firmware does not clear untouched buffer bytes between frames.

### 4.1 `0xA1` (`CELLS_A`) — Cells 1..8 & Pack Voltage

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xA1`, `setSeq` |
| `2..17` | `8 × uint16` | `cellMv[0..7]` | Cells `1..8` in `mV`. Display `"Open"` / `"--"` if `0`. |
| `18..19` | `uint16` | `stack10mV` | Pack voltage: the AFE stack voltage (`0x34`) in `10 mV` (`raw / 100.0` V; clamped at `65535`). Display as `52.40 V`. |

### 4.2 `0xA2` (`CELLS_B`) — Cells 9..14, Die Temp, AFE Status

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xA2`, `setSeq` |
| `2..13` | `6 × uint16` | `cellMv[8..13]` | Cells `9..14` in `mV`. |
| `14..15` | `int16` | `dieTempDc` | AFE internal die temperature in `0.1 °C` (`raw / 10.0` °C). |
| `16..17` | `uint16` | `batteryStatus` | BQ76952 Battery Status (`0x12`): Bit `15` (`0x8000`) = AFE Sleep mode active; Bits `9..8` (`0x0300`) = Security (`11`=Sealed, `01`=FullAccess); Bit `2` (`0x04`) = `CFGUPDATE`? (`POR` = bit `3` `0x08`). |
| `18..19` | `uint16` | `alarmStatus` | BQ76952 Alarm Status (`0x62`). Raw hex diagnostic. |

### 4.3 `0xA3` (`STATUS`) — Hardware Safety, AFE State & CRC Sync

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xA3`, `setSeq` |
| `2` | `uint8` | `safetyA` | BQ76952 Safety Status A: Bit `2` = CUV, Bit `3` = COV, Bit `4` = OCC, Bit `5` = OCD1, Bit `6` = OCD2. |
| `3` | `uint8` | `safetyB` | BQ76952 Safety Status B: Bit `4` = OTC, Bit `5` = OTD, Bit `6` = OTINT. |
| `4` | `uint8` | `safetyC` | BQ76952 Safety Status C: Bit `1` = HWDF, Bit `4` = COVL, Bit `5` = OCD3, Bit `7` = OCDL. |
| `5` | `uint8` | `afeState` | `0`=Idle, `1`=Probing, `2`=Writing settings, `3`=Verifying, `4`=Measuring (`RUN`), `5`=I2C recovery, `6`=Backoff, `7`=Disabling sleep, `8`=Switching REG2. |
| `6` | `uint8` | `lastError` | `0`=None, `1`=NACK, `2`=Timeout, `3`=Bus error, `4`=Wrong device/not ready, `5`=Subcmd echo, `6`=Checksum, `7`=CFG_UPDATE stuck, `8`=Verify mismatch, `9`=Sealed, `10`=I2C driver error. |
| `7` | `uint8` | `configFlags` | Bit `0` (`0x01`) = AFE configured; Bit `1` (`0x02`) = AFE config read-back verified. |
| `8..9` | `uint16` | `appliedCrc` | CRC16 of thresholds currently applied to AFE. |
| `10..11` | `uint16` | `storedCrc` | CRC16 of thresholds stored in NVM (`applied == stored` means AFE is in sync). |
| `12` | `uint8` | `thrSource` | `0`=None, `1`=NVM, `2`=Defaults (RAM), `3`=Defaults (unsaved). |
| `13` | `uint8` | `busRecoveries` | Saturating count of I2C driver reopens. |
| `14..15` | `uint16` | `failedReads` | Saturating count of failed AFE transactions. |
| `16..19` | `uint32` | `uptimeS` | MCU uptime since boot in seconds. |

### 4.4 `0xAF` (`CELL_STATS`) — Min, Max, Delta, Sum Cells

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xAF`, `setSeq` |
| `2..3` | `int16` | `maxCellMv` | Highest cell voltage, `mV`. |
| `4..5` | `int16` | `minCellMv` | Lowest cell voltage, `mV`. |
| `6..7` | `uint16` | `deltaMv` | Cell imbalance `max - min`, `mV`. |
| `8..11` | `uint32` | `cellSumMv` | AFE stack voltage (register `0x34`), `mV`, without the pack offset. |
| `12..15` | `uint32` | `statsCycle` | AFE cycle when these were read (`0` = not read yet). |
| `16` | `uint8` | `flags` | Bit `0` (`0x01`) = stats valid; Bit `1` (`0x02`) = cellMap verified; Bit `2` (`0x04`) = charger balance-lead skew active & corrected (min/max/delta from corrected cells); Bit `3` (`0x08`) = **passive balancing is running**; Bit `4` (`0x10`) = the last reading was not usable; Bit `5` (`0x20`) = bytes `18..19` are sent. |
| `17` | `uint8` | `warnings` | Early warnings, bits `0..5`: COV, CUV, OT, UT, POV, PUV. |
| `18..19` | `uint16` | `balMask` | **Balancing status, in every set** (firmware 0.6.53 and later, only when flag `0x20` is set): cells bleeding now, `VC1`=`bit 0` .. `VC16`=`bit 15`, `0` = none. The same as `0xA9[10..11]`. |

### 4.5 `0xA7` (`HEALTH`) — Live Pack Current & Link Health

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xA7`, `setSeq` |
| `2..5` | `uint32` | `uptimeMs` | MCU uptime in milliseconds (wraps at 49.7 days). |
| `6..9` | `uint32` | `afeCycles` | Completed AFE measurement cycles since boot. |
| `10..13` | 4 B | Unused | Ignore. |
| `14..15` | `int16` | `packCurrent10mA` | **Primary live pack current (CC3)** in `10 mA` units (`+` charging, `-` discharging, `A = raw / 100.0`). **`0x8000` (`-32768`) = not measured yet** (show `"--"`). |
| `16..19` | `uint32` | `notifyFails` | BLE notification allocation/send failures since boot. |

### 4.6 `0xA8` (`MEMORY`) — Disconnects & Reset Reason *(Slow Page)*

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xA8`, `setSeq` |
| `2..11` | 10 B | Unused | Ignore. |
| `12..13` | `uint16` | `disconnects` | BLE disconnects since boot (saturating). |
| `14` | `uint8` | `lastGapReason` | Last HCI/GAP disconnect reason byte (`0x08`=timeout, `0x13`=phone closed, `0x16`=BMS closed). |
| `15` | `uint8` | `usageStatus` | `0` = Usage NVM healthy; non-zero = usage NV error. |
| `16..19` | `uint32` | `pmctlResetReason` | Raw CC2340 PMCTL reset reason register. |

### 4.7 `0xA9` (`MODEL`) — SOC & Battery Operating State *(Slow Page)*

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xA9`, `setSeq` |
| `2` | `uint8` | `socPercent` | Battery State of Charge (`0..100` %). Show only once `ready == 1` (`255` or wait while `ready == 0`). |
| `3` | `uint8` | `balConfirm` | `0xB1` = bytes `14..15` are valid, `0xB0` = the AFE has not answered yet. Any other value: older firmware, ignore bytes `14..15`. |
| `4` | `uint8` | `batteryState` | **`0`** = Standby<br>**`2`** = Discharge<br>**`3`** = Charge<br>**`5`** = Configuration confirmation<br>**`6`** = OTA update<br>**`11`** = Sleep<br>**`12`** = Storage |
| `5` | `uint8` | `ready` | `1` = SOC valid, `0` = waiting for startup samples. |
| `6..9` | `uint32` | `modelCycle` | AFE cycle of this model snapshot. |
| `10..11` | `uint16` | `balMask` | Cells the firmware wants to bleed (`VC1`=`bit 0` .. `VC16`=`bit 15`, `0` = none). |
| `12..13` | `uint16` | `storageTargetMv` | Active per-cell storage bleed target in `mV` (`BmsConfig.storageMv`). |
| `14..15` | `uint16` | `balActive` | Cells the AFE itself reports as bleeding (same bits), read back 2.5 s after each mask write; the mask is written every 5 s. |
| `16..19` | `uint32` | `usageSeconds` | Cumulative operating seconds stored in NVM. |

### 4.8 `0xAA` (`NTC`) — All 6 Thermistors & Peripheral Faults *(Slow Page)*

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xAA`, `setSeq` |
| `2..13` | `6 × int16` | `ntcDc[0..5]` | **All 6 thermistor channels** (`0`=NTC1 .. `5`=NTC6, as numbered on the board connector) in `0.1 °C` (`°C = raw / 10.0`).<br>- `raw <= -450` (`-45.0 °C`): sensor **Open / not fitted**<br>- `raw >= 1400` (`+140.0 °C`): sensor **Shorted** |
| `14` | `uint8` | `ntcMeasuredMask` | Bit `n` (`0..5`) = channel measured (`0x3F` when all 6 active; `0` = not measured yet). |
| `15` | `uint8` | `periphFaults` | Bits `3..0` = active, Bits `7..4` = latched since boot:<br>- Bit `0`/`4`: AFE retry<br>- Bit `1`/`5`: I2C driver recovery<br>- Bit `2`/`6`: BLE notify error<br>- Bit `3`/`7`: Usage NVM storage error |
| `16..19` | `uint32` | `cycle` | AFE cycle of this snapshot. |

#### Thermistor count and order

The dashboard uses **Configuration → Read live → Active NTC count (1–6)**. Set the count to the number of sensors installed in order, select **Stage field**, then **Submit changes** in Standby. Stay connected and hold SW1 for 3 seconds during the 12-second confirmation window. Check the result and read the live count again. The value at byte 88 of the joined 0xAE record is a count despite its legacy name.

| Count | Last sensor included | Direct register | 0xAA data bytes | 0xAA byte 14 after AFE verification |
|---:|---|---|---|---|
| 1 | NTC1 on TS1 | 0x70 | 2–3 | 0x01 |
| 2 | NTC2 on DDSG (12S) or TS2 (14S) | 0x7A or 0x72 | 4–5 | 0x03 |
| 3 | NTC3 on TS3 | 0x74 | 6–7 | 0x07 |
| 4 | NTC4 on CFETOFF | 0x6A | 8–9 | 0x0F |
| 5 | NTC5 on DFETOFF | 0x6C | 10–11 | 0x1F |
| 6 | NTC6 on DCHG | 0x78 | 12–13 | 0x3F |

Up to firmware 0.6.52 the 12S board sent NTC2 last (NTC1, NTC3, NTC4, NTC5, NTC6, NTC2). From 0.6.53 value `n` is NTC `n+1`. The frame is the same, so the app needs no change.

For a BLE client, write `19 17 00 01 06` to 0xFFF3 for six sensors. Only the final byte changes for counts 1–6. Wait for a successful 0xA6 acknowledgement, submit `1A 01 00 00`, and complete SW1 confirmation. Read back with `18 00 00 00`. Never send 0x3F as a count. The 0xAA notification on 0xFFF4 uses the mask in the last column.

If the mask stays zero, check **Faults and recovery → Board configuration → Settings on the AFE**. Byte 7 of 0xA3 contains the applied and verified bits. With verified setup, a nonzero count and a completed slow temperature sample, the mask should match the table. A sealed AFE or a failed configuration readback prevents verified temperatures. Previously saved zero counts remain readable and can be corrected in Configuration.

The order above also applies to trims and protection bits. Check existing channel-specific offsets after changing the harness. Pre-change fault history uses the previous channel order and is not rewritten on upgrade. [BQ76952 reference, direct temperature commands](https://www.ti.com/lit/ug/sluuby2b/sluuby2b.pdf#page=25).

### 4.9 `0xAB` (`FAULT_MAP`) — Unified Active/Latched Faults, POV/PUV & Fault Log Sequence *(Slow Page)*

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xAB`, `setSeq` |
| `2..5` | `uint32` | `activeFaults` | Currently active 32-bit fault bitmap (bit table below). |
| `6..9` | `uint32` | `latchedFaults` | All fault bits that have risen since boot. |
| `10..13` | `uint32` | `faultCycle` | AFE cycle when fault map updated. |
| `14` | `uint8` | `reg2Outcome` | Result of last `0x15` REG2 request (`0`=none, `1`=pending, `2`=on, `3`=off, `4..10`=error). |
| `15` | `uint8` | `reg2Live` | `0`=power-up default, `1`=on, `2`=off, `3`=unknown. |
| `16` | `uint8` | `reg12Config` | Live AFE REG12 config register (`0xCD` = REG1 3.3V on). |
| `17` | `uint8` | `reg12Sent` | Last `REG12_CONTROL` command sent. |
| `18..19` | `uint16` | `newestLogSeq16` | Low 16 bits of newest stored fault log sequence. **Whenever this changes, fetch the new fault records: as many as it grew by (`0x16 00 00 00`, `0x16 01 00 00`, ..).** Faults that start together have a record each. |

#### The Fault Bitmap — FROZEN (firmware 0.6.56, protocol 11)

One `uint32`, shared by `0xAB`, advertising `[13..14]` (bits `0..15`) and the fault log. The same for `buildMode` 1 and 2. Bits will not be moved or reused.

| Bit | Hex Mask | Fault | Group | Logged | Stops charging |
|---|---|---|---|---|---|
| `0` | `0x00000001` | Cell overvoltage | BMS | Yes | Yes |
| `1` | `0x00000002` | Cell undervoltage | BMS | Yes | No |
| `2` | `0x00000004` | Charge overcurrent *(`buildMode` 2)* | BMS | Yes | Yes |
| `3` | `0x00000008` | Discharge overcurrent *(`buildMode` 2)* | BMS | Yes | No |
| `4` | `0x00000010` | Pack overvoltage | BMS | Yes | Yes |
| `5` | `0x00000020` | Pack undervoltage | BMS | Yes | No |
| `6` | `0x00000040` | **Current sensor fault** *(`buildMode` 2, new)* | BMS | Yes | No |
| `7` | `0x00000080` | **Undertemperature** *(new)* | BMS | Yes | Yes |
| `8` | `0x00000100` | AFE chip overtemperature | BMS | Yes | No |
| `9` | `0x00000200` | **Thermistor open or shorted** *(new)* | BMS | **No** | No |
| `10..11` | – | Reserved, `0` | – | – | – |
| `12` | `0x00001000` | **Overtemperature** *(before: any thermistor protection)* | BMS | Yes | Yes |
| `13` | `0x00002000` | Open cell wire. The open cell is sent as `0`; the next one reads too high | BMS | Yes | Only when found in Charge |
| `14` | `0x00004000` | AFE sealed | Status | No | No |
| `15` | `0x00008000` | AFE power-on reset | Status | No | No |
| `16..23` | – | Reserved for BMS faults, `0` | – | – | – |
| `24` | `0x01000000` | **AFE read error, retrying** | Peripheral | No | No |
| `25` | `0x02000000` | **I2C restarted** | Peripheral | No | No |
| `26` | `0x04000000` | **BLE send error** | Peripheral | No | No |
| `27` | `0x08000000` | **Storage error** | Peripheral | No | No |
| `28` | `0x10000000` | AFE internal failure | Peripheral | No | No |
| `29..30` | – | Reserved, `0` | – | – | – |
| `31` | `0x80000000` | AFE communication lost: no data for 10 s | Peripheral | No | No |

Masks: BMS `0x000033FF`, status `0x0000C000`, peripheral `0x9F000000`, logged `0x000031FF`, stops charging `0x00003095`, only with `buildMode` 2 `0x0000004C`. Bits `24..27` are the low nibble of the peripheral byte (`0xAA[15]`, advertising `[15]`).

- **Stopping the charge:** nothing starts a cut in Discharge. A cut holds until its fault clears.
- **Sleep:** a BMS fault wakes the board and keeps it awake. An undervoltage does so only while a shutdown voltage is set (Section 5.2, ID `24`) and not reached.
- **Current sensor:** the current reads over 320 A for 3 s, or no current is read while the average cell moves by 150 mV within 30 min.

### 4.10 `0xB1` (`MODEL_CYC`) — Cycle Count & Integrator *(Slow Page)*

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xB1`, `setSeq` |
| `2..5` | `float32` | `cycleCount` | IEEE-754 32-bit float total battery cycles (display integer/rounded cycle count). |
| `6..9` | `float32` | `capacitySum` | Progress towards the next cycle. **Voltage mode** (`buildMode` 1): `0..50`, so `partial = capacitySum / 50`. **Current mode** (`buildMode` 2): the charge that went in and out, in Ah, so `partial = capacitySum / (2 x capacityMah / 1000)` (22 Ah: `0..44`). |
| `10..13` | 4 B | Unused | Ignore. |
| `14..17` | `uint32` | `afeCycle` | AFE cycle number. |
| `18` | `uint8` | `cycleChartState` | Model sub-chart state. |
| `19` | `uint8` | `sampleValid` | Bit `0` = `1` if last model step was valid. |

### 4.11 `0xB3` (`BENCH`) — Charge MOSFET (`DIO23`) & NTC Protection Masks *(Slow Page)*

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xB3`, `setSeq` |
| `2..5` | `uint32` | `socGained` | Cumulative positive SOC points. |
| `6..7` | `int16` | `cc3Raw` | CC3 current in AFE `currentUnit` (offset `8`). |
| `8` | `uint8` | `currentUnit` | `1`=0.1 mA, `2`=1 mA, `3`=10 mA, `4`=100 mA (`0`=unknown / not read yet). |
| `9` | `uint8` | `chargeMosfetOn` | **`DIO23` level:** `1` = Charging Allowed (High), `0` = Charge Cut Off (Low). |
| `10` | `uint8` | `cutReasons` | Bitmask of why `DIO23` is cut off (`0` = allowed):<br>- Bit `0` (`0x01`): Cell OV (`COV`/`COVL`)<br>- Bit `1` (`0x02`): Charge Overcurrent (`OCC`)<br>- Bit `2` (`0x04`): Any NTC over-temp trip<br>- Bit `3` (`0x08`): Any NTC under-temp trip<br>- Bit `4` (`0x10`): Manual App cut-off (`0x1B 00`)<br>- **Bit `5` (`0x20`): Firmware Pack OV (`POV`)**<br>- Bit `6` (`0x40`): Open cell wire found in Charge<br>- Bit `7` (`0x80`): No protection: start-up failure |
| `11` | `uint8` | `ntcOpenMask` | Bit `n` (`0..5`) = thermistor `n` open (`<= -45.0 °C`). On an enabled sensor it sets fault bit `9` after `otDelayMs` (configuration field `29`). It does not cut charging. |
| `12` | `uint8` | `ntcShortMask` | Bit `n` (`0..5`) = thermistor `n` shorted (`>= 140.0 °C`). As open. |
| `13` | `uint8` | `ntcOverMask` | Bit `n` (`0..5`) = charge over-temp active on thermistor `n`. |
| `14` | `uint8` | `ntcUnderMask` | Bit `n` (`0..5`) = charge under-temp active on thermistor `n`. |
| `15` | `uint8` | `warnMask` | Active warnings: bit `0` cell OV, `1` cell UV, `2` OT, `3` UT, `4` pack OV, `5` pack UV. |
| `16` | `uint8` | `buzzer` | `1` = buzzer on, `2` = switched off with `0x24`, `0` = firmware without the command. |
| `17..19` | 3 B | Reserved (`0`) | Ignore. |

### 4.12 `0xB4` (`CURRENTS`) — CC3 Raw ADC Counts & Shunt Value *(Slow Page, after `0xB3`)*

| Offset | Type | Field | Parsing & Display |
|---|---|---|---|
| `0..1` | `uint8[2]` | Header | `0xB4`, `setSeq` |
| `2..3` | `int16` | `cc3Current` | Signed CC3 current in `currentUnit` (`+` charging). |
| `4..7` | `int32` | `cc3Counts` | Raw CC3 coulomb counter ADC counts (`~29.56 nV/count` across SRP-SRN, unscaled). |
| `8` | `uint8` | `currentUnit` | `1`=0.1 mA, `2`=1 mA, `3`=10 mA, `4`=100 mA (`0`=unknown). |
| `9..10` | `uint16` | `shuntUohm` | Active effective shunt in `µΩ` (`BmsConfig.shuntUohmX10` rounded; default `110 µΩ`). |
| `11` | `uint8` | `ageCycles` | AFE cycles since CC3/DASTATUS5 read (`0xFF` = not read yet). |
| `12..19` | 8 B | Unused | Ignore. |

---

## 5. Every BLE Command (`0xFFF3`) — Request, Response, Parsing & UI Behavior

### 5.1 Read Protection Thresholds — `0x10`

- **Send (4 bytes):** `10 00 00 00`
- **Response:**
  1. ACK `0xA6` (`cmd = 0x10`, `result = 0`): **`ACK[4]` = total threshold frames (`3` on Protocol 10+)**. *(Older Protocol `<= 9` sets `ACK[4] = 0` and sends 2 frames.)*
  2. Frame **`0xA4`** (`[2..19]` = field IDs `0..8`, 2 bytes each)
  3. Frame **`0xA5`** (`[2..19]` = field IDs `9..17`, 2 bytes each; with `buildMode = 1`, IDs `12..17` read `0`)
  4. Frame **`0xB5`** (`[2..13]` = **Pack OV/UV field IDs `18..23`**, 2 bytes each, and `[14..15]` = **ID `24`, shutdown voltage** (firmware 0.6.56), and `[16..19]` = **IDs `25..28`, one byte each** in seconds (firmware 0.6.57; `0` = older firmware); `ACK[4] == 3` tells the app to expect `0xB5`)
- **App Parsing & Display:** Buffer the `0xA4`, `0xA5`, and `0xB5` payloads matching the same `setSeq` byte `[1]` as the ACK (`0xA4[2..19] + 0xA5[2..19] + 0xB5[2..13]` = `48 bytes`), unpack as signed/unsigned 16-bit values per the table below, and populate the **Protection Thresholds** screen.

### 5.2 Set One Protection Threshold — `0x11` & Reset Defaults — `0x12`

- **Set Field `0x11` (4 bytes):** `11 <fieldId> <valLo> <valHi>` (little-endian `int16`/`uint16`)
  - Example: Set `covTripMv` (ID `0`) to `4300 mV` (`0x10CC`) -> `11 00 CC 10`
  - Example: Set `packOvTrip10mV` (ID `18`) to `60.00 V` (`6000 = 0x1770`) -> `11 12 70 17`
- **Reset All Defaults `0x12` (`4 + len` bytes):** `12 00 00 <len> <password in ASCII>`
  - Default password **`12345`** (firmware 0.6.55 and later, while no other is stored): `12 00 00 05 31 32 33 34 35`. Firmware up to 0.6.54 without a stored password accepts any, also `12 00 00 00`.
  - Wrong or missing password: `result = 8`. After 3 wrong tries `result = 9` for 60 s.
  - **Set a password** (1..10 printable characters, configuration field `15`): `19 0F 00 <len> <password>`, then `1A 01 00 00` and SW1. For `1234`: `19 0F 00 04 31 32 33 34`. `19 0F 00 00` goes back to the default.
- **Automatic Pack OV/UV Sync Rule:** Whenever the app edits cell OV/UV (`0`..`3`) or `cellMap` (`11`) via `0x11`, firmware automatically recalculates `packOvTrip10mV`, `packOvClear10mV`, `packUvTrip10mV`, and `packUvClear10mV` as `round(cellMv * activeCells / 10)`. Editing IDs `18`..`23` directly overrides Pack OV/UV independently.
- **Confirmation Behavior:**
  - Accepted (`ACK result = 0`) only when BMS is in **Standby (`0`, not Storage)**. Otherwise returns `result = 7`.
  - If validation fails across the whole 29-field set, returns `result = 3` and stages nothing.
  - **Production (`BMS_CFG_REQUIRE_SW1_CONFIRM = 1`):** Prompt the user to **hold physical button `SW1` for 3 s within 12 s**, then re-send `0x10` (`10 00 00 00`) after confirmation to verify the new values & `storedCrc == appliedCrc` in `0xA3`. *(In no-button test builds `SW1=0`, it auto-applies after ~1 s.)*

#### Complete Protection Threshold Field Table (IDs `0..28`)

| ID | Field Name | Type | Unit | Valid Range | Default | Scope / Build |
|---|---|---|---|---|---|---|
| `0` | `covTripMv` | `uint16` | mV | `4100..4400` | `4250` | HW AFE COV (also auto-updates ID `18`) |
| `1` | `covClearMv` | `uint16` | mV | `< covTrip`, hyst `<= 1012` | `4210` | HW AFE COV recovery (auto-updates ID `19`) |
| `2` | `cuvTripMv` | `uint16` | mV | `2500..3200` | `2800` | HW AFE CUV (also auto-updates ID `20`) |
| `3` | `cuvClearMv` | `uint16` | mV | `> cuvTrip`, `< covClear`, hyst `<= 1012` | `3000` | HW AFE CUV recovery (auto-updates ID `21`) |
| `4` | `covDelayMs` | `uint16` | ms | `10..6700` | `6700` | HW AFE COV delay (3.3 ms steps) |
| `5` | `cuvDelayMs` | `uint16` | ms | `10..6700` | `6700` | HW AFE CUV delay (3.3 ms steps) |
| `6` | `fullChargeMv` | `uint16` | mV | `> cuvClear && <= covTrip` | `4200` | Model full-charge threshold |
| `7` | `otTripDc` | `int16` | `0.1 °C` | `450..850` (`45.0..85.0 °C`) | `600` | Overtemperature trip |
| `8` | `otClearDc` | `int16` | `0.1 °C` | `350..(otTrip - 1)` | `550` | Overtemperature recovery |
| `9` | `utTripDc` | `int16` | `0.1 °C` | `-200..100` (`-20.0..10.0 °C`) | `0` | Undertemperature trip |
| `10` | `utClearDc` | `int16` | `0.1 °C` | `(utTrip + 1)..150` | `50` | Undertemperature recovery |
| `11` | `cellMap` | `uint16` | bitmask | bits `0, 1, 15` set, `>= 3` bits | `0xCFFF` (14S) | Active BQ76952 VC inputs (auto-updates `18..21`) |
| `12` | `occTrip10mA` | `uint16` | `10 mA` | `500..32700` (`5..327 A`) | `3500` (`35 A`) | **`buildMode = 2` only** |
| `13` | `occDelayMs` | `uint16` | ms | `3..419` | `419` | **`buildMode = 2` only** |
| `14` | `ocd1Trip10mA` | `uint16` | `10 mA` | `500..32700` | `11000` (`110 A`) | **`buildMode = 2` only** |
| `15` | `ocd1DelayMs` | `uint16` | ms | `3..419` | `419` | **`buildMode = 2` only** |
| `16` | `ocd2Trip10mA` | `uint16` | `10 mA` | `500..32700`, `>= ocd1Trip` | `16500` (`165 A`) | **`buildMode = 2` only** |
| `17` | `ocd2DelayMs` | `uint16` | ms | `3..419`, `<= ocd1Delay` | `7` | **`buildMode = 2` only** |
| **`18`** | **`packOvTrip10mV`** | `uint16` | `10 mV` | `1200..7200` (`12.00..72.00 V`) | `5950` (`59.50 V`) | **FW Pack OV trip (both builds)** |
| **`19`** | **`packOvClear10mV`** | `uint16` | `10 mV` | `< trip`, hyst `<= 1500`, `> uvClear` | `5894` (`58.94 V`) | **FW Pack OV recovery (both builds)** |
| **`20`** | **`packUvTrip10mV`** | `uint16` | `10 mV` | `750..5500` (`7.50..55.00 V`) | `3920` (`39.20 V`) | **FW Pack UV trip (both builds)** |
| **`21`** | **`packUvClear10mV`** | `uint16` | `10 mV` | `> trip`, hyst `<= 1500`, `< ovClear` | `4200` (`42.00 V`) | **FW Pack UV recovery (both builds)** |
| **`22`** | **`packOvDelayMs`** | `uint16` | ms | `10..60000` | `6700` | **FW Pack OV trip & clear hold (both builds)** |
| **`23`** | **`packUvDelayMs`** | `uint16` | ms | `10..60000` | `6700` | **FW Pack UV trip & clear hold (both builds)** |
| **`24`** | **`shutdownMv`** | `uint16` | mV | `0` = off, or `2000..(cuvTrip - 50)` | `0` (off) | **The board switches itself off** when the lowest cell has been at or under this for 30 s at rest (firmware 0.6.56) |
| **`25`** | **`otDetectS`** | `uint16` | s | `1..250` | `10` | Overtemperature must last this long to become a fault (firmware 0.6.57) |
| **`26`** | **`otRecoveryS`** | `uint16` | s | `1..250` | `10` | At or under `otClearDc` this long: overtemperature is over (firmware 0.6.57) |
| **`27`** | **`utDetectS`** | `uint16` | s | `1..250` | `10` | Undertemperature must last this long to become a fault (firmware 0.6.57) |
| **`28`** | **`utRecoveryS`** | `uint16` | s | `1..250` | `10` | At or over `utClearDc` this long: undertemperature is over (firmware 0.6.57) |

**Temperature times (IDs `25..28`).** Example, detect overtemperature after 5 s: `11 19 05 00`, then SW1. A board that never had them starts with the value of configuration field `29` (`otDelayMs`) in all four. The reset `0x12` sets 10 s.

**Shutdown voltage (ID `24`).** Example, 2.50 V (`2500 = 0x09C4`): `11 18 C4 09`, then SW1. With it set, an undervoltage keeps the board awake (buzzer, advertising) until the lowest cell reaches it. Then the board stores everything and switches off its AFE and with it itself: **BLE is gone until the AFE is woken by hardware** (charger or wake pin). Never while charging or discharging, with an open cell wire, or in the first 5 minutes after a start. The 14S board cannot switch off (a thermistor is on the AFE's wake pin): there it goes to Sleep instead.

### 5.3 Clock Sync — `0x13` & Read Clock — `0x14`

Because the clock is `0` after a power loss (from firmware 0.6.54 it survives a watchdog, OTA or error restart), **always sync the clock right after connecting**:
- **Set Clock `0x13` (9 bytes):** `13` + 8-byte `uint64` UTC Unix **seconds** (`1 .. 253402300799`)
  - Flutter/Dart example: `epochSec = DateTime.now().toUtc().millisecondsSinceEpoch ~/ 1000`
  - JS/React Native example: `BigInt(Math.floor(Date.now() / 1000))` written as little-endian `uint64`
  - Example packet for `1734092400`: `13 70 34 5C 67 00 00 00 00`
- **Read Clock `0x14` (4 bytes):** `14 00 00 00`
- **ACK (`0xA6` for both `0x13` & `0x14`):** `ACK[4..11]` = `uint64` board UTC Unix seconds (`0` = not synced yet).
- **UI Display:** Show `"Board UTC: synced (<timestamp>)"` or alert `"Clock unsynced — sync to save fault logs"` when `0`. Faults captured after the `60 s` boot guard stay buffered in RAM (`WAIT_CLOCK`) and write to flash with exact back-calculated timestamps the moment `0x13` runs, about one a second for each fault, also while connected (firmware 0.6.54; before that only after the disconnect). Without `0x13` they are lost when the power goes.

### 5.4 SOC Display / REG2 Power — `0x15`

- **Send (4 bytes):** `15 01 00 00` (Turn ON) or `15 00 00 00` (Turn OFF)
- **ACK:** `result = 0` when queued. Reflect actual live status from `0xAB[14..15]` (`reg2Outcome`, `reg2Live`).

### 5.5 Fault Log — `0x16` (new format, firmware 0.6.56, protocol 11)

The BMS stores up to **420 records** of `48 bytes` in flash and always keeps at least the newest 378. **One record per fault**, with only the readings that belong to it. Logged are the BMS faults of Section 4.9 except bit `9`. Fault edges in the first `60 s` after boot are ignored, and nothing is written before the clock (`0x13`) is set.

**After the update from older firmware the old records are not shown any more** (read them out before updating). The sequence numbers go on.

#### Read Summary: `16 FF 00 00`
Returns `ACK[3] = 0` with summary metadata in `ACK[4..19]`:

| ACK Offset | Type | Field | Meaning |
|---|---|---|---|
| `4..7` | `uint32` | `lastSeq` | Newest stored record sequence (`0` if log empty). |
| `8` | `uint8` | – | Record count, at most `255`. For old apps: **use `[12..13]`**. |
| `9` | `uint8` | `newFormat` | `255` = this format. Older firmware: its log depth (`210`, `125`, `100`). |
| `10..11` | `uint16` | `writeFailures` | Saturating flash erase/write failures. |
| `12..13` | `uint16` | **`storedCount`** | Records in flash (`0..420`). |
| `14` | `uint8` | `tokens` | Flash wear-limiter write tokens left (`max 20`). |
| `15` | `uint8` | `status` | Bit `1`: last write failed<br>**Bit `2` (`0x04`): a fault waits for the `0x13` clock sync** |
| `16..19` | `uint32` | `pendingFaults` | Fault bitmap waiting in RAM to be written. |

#### Read a Record
`age = 0` is the newest, `storedCount - 1` the oldest.

- `age` `0..254`: `16 <age> 00 00`
- any age, also 255 and more: `16 <ageLo> <ageHi> 01`

After `ACK[3] = 0` the BMS sends **3 frames `0xAC`**: `[2]` = low byte of `age`, `[3]` = `0x30`, `0x31`, `0x32`, `[4..19]` = 16 bytes each. Join them to 48 bytes. `[3] = 0x80` = no such record: stop. *(Older firmware: `0x60..0x65` = 96 bytes.)*

#### The 48-Byte Record

| Offset | Type | Field | Meaning |
|---|---|---|---|
| `0..3` | `uint32` | `seq` | Record number, rising by one. |
| `4..7` | `uint32` | `epoch` | UTC Unix time when the fault started. |
| `8..9` | `uint16` | `cycle` | Whole charge cycles then. |
| `10` | `uint8` | `fault` | **Bit number** in the fault bitmap (`0..13`), not a mask. |
| `11` | `uint8` | `info` | High nibble `5` = this format. **Low nibble: pack state then** (`0` Standby, `2` Discharge, `3` Charge, `11` Sleep, `12` Storage, `15` unknown). |
| `12..39` | 28 B | `snapshot` | Depends on `fault`, see below. The rest is `0`. |
| `40..43` | `uint32` | `clearEpoch` | UTC Unix time when it cleared. `0` = still active, or not recorded. |
| `44..45` | 2 B | – | `0`. |
| `46..47` | `uint16` | `crc16` | CRC16-CCITT (`init 0xFFFF`, `poly 0x1021`) over bytes `0..45`. |

| `fault` | `snapshot` | Unit, special values |
|---|---|---|
| `0`, `1`, `4`, `5`, `13` (voltage, open wire) | `uint16 cellMv[14]`: cell 1.. of the pack | mV. `0xFFFF` = the pack has no such cell: skip it. `0` = open cell |
| `2`, `3`, `6` (current) | `int32 currentMa` | mA, `+` charging. `0x80000000` = not measured |
| `7`, `12` (temperature) | `int16 ntcDc[6]`: NTC1..NTC6 | `0.1 °C`. `<= -450` open, `>= 1400` shorted, `-32768` not measured |
| `8` (AFE chip) | `int16 afeDc` | `0.1 °C`. `-32768` = not measured |

- The values are those of the moment the fault started. They do not change while it lasts.
- When the fault clears, `clearEpoch` is added to the **same** record: `seq` and `0xAB[18..19]` stay. Read records with `clearEpoch = 0` again after each connection.
- A fault that is still active after a restart stays in its record. If it ended while the board was off, `clearEpoch` stays `0`.
- Ages count from the last summary or `age 0` request, so a record written during a read-out does not shift them.

### 5.6 Device & Version Info — `0x17`

- **Send (4 bytes):** `17 00 00 00`
- **ACK `[4..19]` + Follow-up Frame `0xAD`:**

| ACK Offset | Size | Meaning | Frame `0xAD` Offset | Size | Meaning |
|---|---|---|---|---|---|
| `4, 5, 6` | 3 B | FW `major`, `minor`, `patch` | `2..7` | `3 × uint16` | Adv published, refused, re-enabled |
| `7` | `uint8` | Protocol version (`11`) | `8..11` | `4 × uint8` | Last adv err, attached, adv format (`5`), `255` (log depth: Section 5.5) |
| `8..9` | `uint16` | AFE Device ID (`0x7695`) | `12..14` | `uint16 + uint8` | Stalled-link drop count & last status (`0xFF`=none) |
| `10..11` | `uint16` | Active `cellMap` (`0xCFFF` = 14S) | `15..18` | `4 × uint8` | Last self-reset: source, code, sub, minutes run |
| `12..13` | `2 × uint8` | AFE config flags, REG12 config | `19` | `uint8` | Bit `7` (`0x80`) = diagnostics present, Bit `0` = WDT running; Bits `1..3` = bench flags (`0x02` dummy fault, `0x04` calibration, `0x08` GUI test controls) |
| `14..17` | `2 × uint16` | Applied CRC, Stored CRC | | | *(Ignore other bits if bit `7` is `0`)* |
| `18..19` | `2 × uint8` | Thr source, AFE state | | | |

### 5.7 Device Configuration Record — `0x18`, `0x19`, `0x1A`

#### Read Config & Status: `18 <what> 00 00`
- `18 00 00 00`: Reads **live** 172-byte record (`ACK` + **11 × `0xAE`** frames, parts `0..10` at `0xAE[3]`, copying `0xAE[4..19]` and keeping the first `172` bytes. Take both numbers from the ACK (`[14..15]`, `[16]`): older firmware sent 156 bytes in 10; password bytes `[136..146]` are always masked to `0`).
- `18 01 00 00`: Reads **staged** record while editing.
- `18 FF 00 00`: Reads **status in ACK only** (no `0xAE` frames).

| ACK Offset | Type | Meaning |
|---|---|---|
| `4` | `uint8` | `editState`: `0`=Idle, `1`=Editing, `2`=Waiting for `SW1` confirmation |
| `5` | `uint8` | `lastResult`: `0`=None, `1`=Confirmed & saved, `2`=Expired (`SW1` not held), `3`=Discarded, `4`=NVM write failed, `5`=Refused (validation) |
| `6` | `uint8` | `source`: `0`=None, `1`=NVM, `2`=Defaults, `3`=Defaults unsaved |
| `7` | `uint8` | `secondsLeft`: Remaining confirmation countdown (`0..12` s while state `2`) |
| `8..11` | `uint32` | `sequence`: Live NVM generation number |
| `12..13` | `uint16` | `crc16`: CRC16 of live record |
| `14..15` | `uint16` | `recordSize`: `172` |
| `16` | `uint8` | `parts`: `11` |
| `17` | `uint8` | `hasPassword`: `1` = `0x12` needs a password (always from firmware 0.6.55), `0` = none stored |
| `18` | `uint8` | `shuntCalWritable`: `1` = calibration can be written, `0` = compiled out |
| `19` | `uint8` | `cfgVersion`: `6` |

#### Stage Field `0x19` & Commit/Discard `0x1A`
1. Check `batteryState == 0` (Standby, not Storage): writes in any other state answer `7`.
2. Send one or more **`0x19`** writes: `19 <fieldId> <indexOrOffset> <len> <dataBytes...>`
   - **Numeric scalar / array item:** `index` = element index (`0` for scalar, `0..13` for `cellOffsetMv`, `0..5` for NTC arrays); `len` = `1`, `2`, or `4`; `data` = little endian.
   - **ASCII string (`chemistry`, `deviceName`, `batteryId`):** send up to `16` bytes per write. Start with `offset = 0` (clears buffer first). For `17..20`-byte names, follow with a second write at `offset = 16` for the remaining bytes + optional NUL. `deviceName` **must begin with `"Vouwl"`**.
   - **Idle timeout:** Editing state discards if no `0x19`/`0x1A` arrives within `60 s`.
   - Fields that were written but not submitted are saved too when SW1 confirms thresholds staged with `0x11`/`0x12` (firmware 0.6.55).
3. Send **Submit**: `1A 01 00 00` (or **Discard**: `1A 00 00 00`).
   - If ACK result `3`: validation failed; still in Editing so you can fix fields and re-submit.
   - If ACK result `0`: enters confirmation state (`editState = 2`).
4. **Confirm & Verify:**
   - Prompt the user to **hold physical button `SW1` for 3 s within 12 s** (`BMS_CFG_REQUIRE_SW1_CONFIRM = 1`). On the bench `1E 01 00 00` does the same (Section 7).
   - Poll `18 FF 00 00` every `~400 ms` until `ACK[4] == 0`, check `ACK[5] == 1` (Confirmed & saved), then re-read `18 00 00 00`.

#### Complete 172-Byte Configuration Record Table (IDs `0..39`)

| Offset | Field ID | Name | Type | Unit / Meaning | Valid Range |
|---|---|---|---|---|---|
| `0..3` | `3` | `maxChargeCurrentMa` | `uint32` | mA | `1..60000` (default `35000`) |
| `4..7` | `4` | `maxDischargeCurrentMa` | `uint32` | mA | `1..160000` (default `110000`) |
| `8..11` | `10` | `autoStorageMinutes` | `uint32` | minutes (`0` = off) | `0..525600` (default `0`) |
| `12..15` | `19` | `currentCalClampMa` | `int32` | Clamp meter mA (`shuntCalWritable==1`) | `>= 1` (default `1`) |
| `16..19` | `20` | `currentCalAfeMa` | `int32` | BMS mA at calibration (`shuntCalWritable==1`) | `>= 1` (default `1`) |
| `20..21` | `2` | `capacityMah` | `uint16` | mAh | `500..60000` (default `30000`) |
| `22..23` | `5` | `balStartMv` | `uint16` | Spread at which passive balancing starts in Standby, after 1 s at or over it, mV. Between its stop limit (`passiveStopMv`) and this nothing changes | `10..500` (default `50`) |
| `24..25` | `6` | `balStopMv` | `uint16` | Stop spread without an active balancer, mV (this build uses `passiveStopMv`) | `0..500`, `< balStartMv` (default `20`) |
| `26..27` | `7` | `balMarginMv` | `uint16` | Balancing margin, mV (stored only: no balancing code uses it) | `0..200` (default `8`) |
| `28..29` | `8` | `balMinCellMv` | `uint16` | Min cell voltage to balance, mV | `3000..4200` (default `3400`) |
| `30..31` | `9` | `storageMv` | `uint16` | Storage bleed target, mV | `3400..4000`, `> cuvTripMv` (default `3800`) |
| `32..33` | `11` | `lvl1LandingDv` | `uint16` | Landing voltage 1 (`0.1 V`) | `0..1000` (`609` = 60.9 V) |
| `34..35` | `12` | `lvl2LandingDv` | `uint16` | Landing voltage 2 (`0.1 V`) | `0..1000` (`469` = 46.9 V) |
| `36..63` | `16` | `cellOffsetMv[14]` | `14×int16` | Trim per cell, mV (index `0..13`) | `-10..10` |
| `64..65` | `17` | `packOffsetMv` | `int16` | Pack (stack) voltage trim, mV | `-10..10` |
| `66..67` | `18` | `shuntUohmX10` | `uint16` | Effective shunt in `0.1 µΩ` (`1100`=`110 µΩ`) | `100..10000` (if `shuntCalWritable==1`) |
| `68..79` | `21` | `ntcNominalR[6]` | `6×uint16` | R25 thermistor ohm (index `0..5`) | `1000..50000` (default `10000`) |
| `80..81` | `24` | `cellIrMilliOhm` | `uint16` | Cell IR, mΩ | `0..65535` |
| `82..87` | `22` | `ntcOffsetC[6]` | `6×int8` | Trim per NTC, °C (index `0..5`) | `-20..20` |
| `88` | `23` | `ntcEnabledMask` | `uint8` | Active thermistor count (`1`=NTC1, `2`=NTC1 and NTC2, `6`=all six) | `1..6` (default `6`, expands to `0x3F` in `0xAA`) |
| `89` | `1` | `cellCount` | `uint8` | Series cells | `1..16` (default `14`) |
| `90..100` | `0` | `chemistry` | `char[11]` | `"SSB"` or `"LiPo"` (4.2 V cells), `"LiHV"` (4.35 V, default) or `"Custom"`; not case-sensitive, anything else counts as LiHV. Selects the SOC curve **and** the voltage-mode state detection (a custom curve full at 4.25 V or less uses the LiPo one) | Up to 10 ASCII chars |
| `101..121` | `13` | `deviceName` | `char[21]` | BLE name (must start with `"Vouwl"`) | `5..20` ASCII chars |
| `122..135` | `14` | `batteryId` | `char[14]` | Pack serial / ID | Up to 13 ASCII chars |
| `136..146` | `15` | `password` | `char[11]` | Password for `0x12`. Always read as `0`, so it cannot be shown | Write only: 1..10 ASCII chars, see Section 5.2 |
| `147` | `25` | `activeStartMv` | `uint8` | Active stage start spread, mV | `1..255`, `> activeStopMv` (default `120`) |
| `148` | `26` | `activeStopMv` | `uint8` | Active -> Passive handoff, mV | `1..255`, `> passiveStopMv` (default `50`) |
| `149` | `27` | `passiveStopMv` | `uint8` | Passive stage stop spread, and how far above the lowest cell a cell must be to bleed, mV. Under `5` counts as `5` | `1..255` (default `10`) |
| `150..151` | `28` | `protRecoveryMs` | `uint16` | AFE fault recovery time, ms (`1 s` steps) | `0..65000` (default `10000`) |
| `152..153` | `29` | `otDelayMs` | `uint16` | Delay of the open or shorted thermistor fault, ms (`1 s` steps). **Up to firmware 0.6.56 also the OT and UT delay: now protection IDs `25..28`** | `0..65000` (default `10000`) |
| `154..170` | `30..38` | warning limits and delays, flight log | | Not listed here; see `BmsConfig` in `5_Storage/bms_config.h` | |
| `171` | `39` | `buildMode` | `uint8` | `1` = voltage build, `2` = current build (see below). Read only since 0.6.58 | the value of the firmware |

#### Current mode and overcurrent protection (`buildMode`, field `39`)

Since firmware 0.6.58 the algorithm is chosen when the firmware is built, and the field only reports it. Writing the value the board already has is accepted and changes nothing; the other value is answered with a range error. To change the algorithm, install the other firmware file: all settings, thresholds, calibration and logs stay.

With the current build (`buildMode` reads `2`):
- State from the measured current, SOC by coulomb counting, `0xA7`/`0xB3`/`0xB4`/advertising carry the current.
- **Threshold IDs `12..17` work** (Section 5.2). In the voltage build they read `0` and a write answers `2`.
- **Charge overcurrent** (`occTrip10mA`, fault bit `2`) cuts `DIO23` for at least 30 s, then tries again.
- **Discharge overcurrent** (`ocd1Trip10mA`, fault bit `3`) is reported and logged. This board cannot disconnect the load.
- The AFE trips by itself after the set delay, but only in 2 mV steps, rounded up: 18 A at 110 µΩ, never under 36 A. The exact limit is checked in firmware once a second and needs two readings. The AFE keeps a discharge fault until the discharge falls under about 3 A.
- There is **no short-circuit protection** (AFE `SCD` stays off).

Fields `3` and `4` (rated charge and discharge current) are information only; the limits are the threshold IDs above.

#### One-Point Shunt Calibration Flow (`shuntCalWritable == 1`, `buildMode == 2`)

1. Run a steady pack current `>= 2 A` (charge or discharge) with a clamp meter on the pack wire.
2. Average `0xA7[14..15]` for ~8 s -> take magnitude in mA (`bmsMa`); read clamp meter magnitude in mA (`meterMa`). Verify `0.25 < (bmsMa / meterMa) < 4`.
3. Stage field `19` (`currentCalClampMa = meterMa`, `int32`), field `20` (`currentCalAfeMa = bmsMa`, `int32`), and send `1A 01 00 00` (+ hold `SW1` 3 s if production).
   - Firmware computes `newShunt = liveShunt * bmsMa / meterMa` and rescales CC Gain & OCC/OCD1/OCD2 automatically.
   - Or directly stage field `18` (`shuntUohmX10`, `uint16`) if the effective shunt is already known (writing field `18` in the same submit overrides fields `19`/`20`).

### 5.8 Charge MOSFET (`DIO23`) Control — `0x1B`

- **Send (4 bytes):** `1B 01 00 00` (Allow Charging) or `1B 00 00 00` (Manual Cut-Off Charging)
- **Behavior:** The faults marked "Stops charging" in Section 4.9 override `1B 01` and force `DIO23` off until they clear. No AFE or peripheral fault and no open or shorted thermistor does (firmware 0.6.56). Check live state via `0xB3[9]` (`1` = High/Allowed, `0` = Low/Cut).

### 5.9 Reset Whole Cycle Counter — `0x1C`

Two-step protected reset (cannot run while a Config confirmation is waiting):
1. Send **`ARM`**: `1C 41 52 4D` (`"ARM"` in ASCII) -> ACK `0`.
2. User must press and hold **`SW1` >= 3 s within 12 s**.
3. While still holding (or right as 3 s hits within 12 s), send **`RST`**: `1C 52 53 54` (`"RST"` in ASCII).
   - Returns ACK `0` on success (or `7` if `SW1` wasn't held for >= 3 s after `ARM`).

### 5.10 Find My Battery — `0x1D`

- **Send (4 bytes):** `1D 01 00 00` (Start / restart 10 s REG2 + buzzer window) or `1D 00 00 00` (Stop)
- **Behavior:** Works in **any battery state** (Sleep, Standby, Charge, Discharge, Storage). Silent while the buzzer is switched off (`0x24`). Note: waking from Sleep by connecting BLE also starts a 10 s find window automatically.

### 5.10a Buzzer On/Off — `0x24` *(firmware 0.6.56)*

- **Send (4 bytes):** `24 00 00 00` (buzzer off) or `24 01 00 00` (on), in any state. ACK `0`; `3` for any other bytes; `5` = older firmware.
- **Behavior:** Off silences everything: faults, warnings and Find My Battery. It stays off until it is switched on or the board restarts. State: `0xB3[16]`.
- **Patterns:** a fault beeps every 500 ms, a warning every 2 s.

### 5.10b Multi-Point Current Calibration — `0x23` *(buildMode `2` only)*

The board fits up to 10 points itself. The result is one shunt value, which sets the AFE gain, and a small table that corrects what is left at each point: a zero offset, or a charge/discharge difference. Every current the board reports or acts on is corrected. **Optional for the app:** the one-point flow (fields `19`/`20`) still works and replaces the table.

| Send | Does |
|---|---|
| `23 01 <n> 00 <bms int16> <meter int16>` | Point `n` (`0..9`, in order; `0` starts a new set). Both in `10 mA`, `+` charging, `-` discharging, `1..320 A`. `bms` is what `0xA7[14..15]` showed at that moment. Accepted in any state, while the current flows. |
| `23 02 <count> 00` | Fits the points and stages the result. Standby only. Then submit with `1A 01 00 00` and confirm as any change (Section 5.7). |
| `23 03 00 00` | Stages "no table" (submit and confirm the same way). |
| `23 04 <n> 00` | Reads point `n` of the table in use. |
| `23 00 00 00` | Status only. |

ACK `[4]` state (`0` idle, `1` staged, `2` saved, `3` NVM write failed), `[5]` points in use, `[6]` most points (`10`), `[7]` the point the fit refused (`0xFF` = none), `[8..9]` shunt in use, `[10..11]` staged shunt (`0.1 µΩ`), `[12..13]`/`[14..15]` AFE reading and real current of the point read.

Results: `3` a point is out of range or does not fit the others (more than 10 % and 0.5 A off, or closer than 0.5 A to another); `6` the board is in voltage mode; `7` not in Standby. The table belongs to its shunt value: writing field `18` ends it.

### 5.11 Pack Voltage Calibration (AFE Pack Gain) — `0x22`

> **Switched off in the current firmware** (`BMS_PACK_GAIN_CAL_ENABLED` `0` in `6_SOC_Indicator/bms_features.h`): `0x22` answers `ACK = 5`, the AFE keeps its factory trim, and the dashboard hides the section.

The pack voltage (`0xA1[18..19]`, advertising, display, Pack OV / Pack UV) is the BQ76952 **stack** reading, direct command `0x34`. A build with this command uses the PACK pin (`0x36`) instead, and the command calibrates it in the AFE itself, through the `Pack Gain` register (`0x91A0`), so every value above changes together. Cell voltages keep TI's factory trim and `cellOffsetMv`.

Do it in **Standby**, with no charger or load, and a trusted meter on the pack terminals.

| Send | Meaning |
|---|---|
| `22 01 <meterMv lo> <meterMv hi>` | The meter reads `meterMv`. The board averages 16 raw PACK readings (about 2 s) and stages the new gain |
| `22 02 00 00` | Stage the return to the factory trim |
| `22 00 00 00` | Status only |

ACK `0xA6` for all three:

| Bytes | Type | Meaning |
|---|---|---|
| `4` | `uint8` | `0` idle, `1` measuring, `2` staged (submit it now), `3` failed |
| `5..6` | `uint16` | Saved gain, `0` = factory trim |
| `7..8` | `uint16` | Staged gain (equals the saved one when nothing is staged) |
| `9..10` | `uint16` | Gain the AFE reported after the last setup, `0` = none reported |
| `11..12` | `uint16` | Mean raw PACK counts of the last measurement |
| `13..16` | `uint32` | PACK voltage now, mV |

1. Send `22 01 ...`, then poll `22 00 00 00` every ~400 ms until byte `4` is `2`.
2. Submit with `1A 01 00 00` and hold `SW1` for 3 s within 12 s, as for any configuration change.
3. The AFE is set up again and the gain is read back. Compare the live pack voltage with the meter.

Example, meter 50.10 V: `22 01 B4 C3`. The gain is `65536 x volts x 100 / counts` (TRM SLUUBY2B 4.10).

- `ACK = 3`: the meter value is more than 5 % away from the present reading. `ACK = 7`: not in Standby, a change is waiting for SW1, or the AFE is sealed or not set up. State `3`: bus error, or the gain would move by more than 10 %.
- Saving a new gain sets `packOffsetMv` to 0. The gain is stored next to the 172-byte record, which does not change. Firmware from before this command ignores a saved record that holds a gain and starts from an older record or the defaults.

### 5.12 Storage Mode Start / Stop — `0x1E 03`

Drains every cell above the storage voltage (field `9`, `storageMv`, default 3800 mV; never below `balMinCellMv`) with the AFE's passive balancing. In every firmware build, whatever `autoStorageMinutes` is.

- **Start (4 bytes):** `1E 03 01 00`, in Standby or Sleep only
- **Stop (4 bytes):** `1E 03 00 00`, back to Standby; no effect when not in Storage
- **ACK `0xA6`:** `[3]` `0` accepted, `7` refused, `3` bad bytes; `[4]` reason; `[5..6]` target in mV

| `[4]` | Why it was refused |
|---|---|
| `1` | Not in Standby or Sleep, no valid reading yet, or a configuration change waits for SW1 |
| `2` | An active fault |
| `3` | No cell is more than 10 mV above the target |
| `4` | Bleeding not allowed now: an enabled thermistor outside 10..60 °C or not fitted, AFE at 70 °C or not set up, charging cut by a protection, or a cell at the OV limit |

- **While it runs:** `0xA9[4]` = `12`, `0xA9[10..11]` = bleeding cells (AFE mask: 12S: bits 0..9 = cells 1..10, bits 14 and 15 = cells 11 and 12; 14S: bits 0..11 = cells 1..12, bits 14 and 15 = cells 13 and 14), `0xA9[12..13]` = `storageMv`. Up to half the cells bleed at once, never two neighbours, also not across the unused inputs. A hot AFE pauses it.
- **It ends** (to Standby) when every cell is at the target, on the stop command, after SW1 is held 10 s, or on a fault; and at once when a charger or load is detected. Disconnecting does not end it. An MCU restart does.

---

## 6. Recommended Mobile UI Screen Mapping

| Screen | Data Sources | User Actions |
|---|---|---|
| **Scanner** | Adv `0xFFFF` Format `2/3/4` (`[0..17]`), Scan Response name | Filter `Vouwl*`; display Name, Product (`IBIS`/`Falcon`/`Merlin`), Build Variant, SOC %, Stack V, Current, Fault badge. |
| **Dashboard / Live** | `0xA1`, `0xA2`, `0xAF`, `0xA7`, `0xA9`, `0xAA`, `0xAB`, `0xB1`, `0xB3`, `0xB4` | Display 14 Cell Voltages + Min/Max/Delta, Stack V, CC3 Pack Current, SOC %, State, Cycle Count, All 6 NTC Temps, Charge MOSFET (`DIO23`) + Cut Reason, Active Faults (including **POV / PUV**). Buttons: **Charge Allow/Cut (`0x1B`)**, **Display REG2 (`0x15`)**, **Find Battery (`0x1D`)**, **Buzzer on/off (`0x24`)**. |
| **Faults & Logs** | `0x16 FF` summary, `0x16 <age>` (3 × `0xAC`), `0xAB[2..9]`, `0xAB[18..19]` | Auto-fetch when `0xAB[18..19]` changes. For each record: date, cycle, fault, pack state, cleared at, and only the readings of that fault. Show BMS and peripheral faults from `0xAB` as active faults, in two groups. Show banner if `summary.status & 0x04` (waiting for clock sync `0x13`). |
| **Protections** | `0x10` (`0xA4` + `0xA5` + `0xB5`) | Edit cell OV/UV, delays, OT/UT, cellMap, **Pack OV/UV (`18..23`)**, **shutdown voltage (`24`)**, **OT/UT detect and recovery times (`25..28`)**, and (with `buildMode = 2`) OCC/OCD1/OCD2 (`12..17`) via `0x11` or Reset via `0x12` (Standby + `SW1` hold in production). |
| **Configuration** | `0x18`, `0xAE`, `0x19`, `0x1A`, `0x17`/`0xAD`, `0x1C` | Edit pack name/chemistry/balancing/storage/recovery timings (`0x19` + `0x1A 01` + `SW1` hold in production). Show Current Calibration card only if `0x18 ACK[18] == 1`. Reset cycle counter (`0x1C`). View FW/Protocol/CRC/Reset diagnostics (`0x17`/`0xAD`). |
| **Firmware Update** | `0xFFC0` TI OAD Service | Check `batteryState` (`0`/`11`/`12`), `SOC >= 30%`, and zero active faults before uploading `.bin` in production. |

---

## 7. Bench-Test Commands

`0xAD[19]` (after `0x17`) says what is compiled in: bit `2` (`0x04`) calibration writable, bit `3` (`0x08`) the two test commands below (`BMS_SW1_TEST_CMD_ENABLED` in `6_SOC_Indicator/bms_features.h`; with `0` they answer `ACK = 5`).

| Send | Does |
|---|---|
| `1E 01 00 00` | Confirms a waiting change as a 3 s hold of `SW1` would. `7` when nothing waits or the pack is not in Standby. |
| `1E 02 00 00` | Shows the SOC display test. |

Storage mode (`1E 03`) is in every build: Section 5.12. Dummy fault injection (`1E 04`) no longer exists.
