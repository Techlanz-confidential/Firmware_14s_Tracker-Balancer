# BLE and dashboard audit — branch `14_test`

Date: 2026-12-03. Scope: the BLE part of the full audit (the user deferred RAM/flash optimization).
Baseline: `14S-Traker-Main` at `d9b1ed7`. Protocol reference: [BLE_COMMUNICATION_PROTOCOL.md](BLE_COMMUNICATION_PROTOCOL.md).

Status words: **Verified** (code inspection plus host test or build output), **Partially verified**, **Not verified** (needs the board / a real central), **Not implemented** (missing in firmware).
Nothing in this report was tested on hardware.

## 1. Firmware BLE path (traced, not assumed)

`main()` → `appMain()` → `BLEAppUtil_init` → BLE task → `App_StackInitDoneHandler` (`1_Init/app_main.c`): thresholds from NVM → `BmsTelemetry_Start` (GATT service 0xFFF0, 333 ms ClockP) → `BmsCore_Start` → `Peripheral_start` (advertising) → `Connection_start` (parameter-update replies).
Per tick: ClockP ISR `BmsTlm_ClockTick` → `BLEAppUtil_invokeFunctionNoData` → BLE task `BmsTlm_Service` → one frame → `GATT_Notification`.
Readings cross from the BMS software interrupt to the BLE task through a seqlock (`BmsCore_GetReading`, 8 bounded retries).

| Area | Finding | Status |
|---|---|---|
| Initialization | Service registered before advertising starts; registration and clock failures returned (the caller ignores them: `// TODO` in `app_main.c`) | Verified (error handling partial) |
| Advertising | Starts at init, restarts on every link end; payload refreshed only with no central (`bms_advertise.c`, prepare/load, host-tested) | Verified |
| Connection | Single central, latency-0 parameter updates only | Verified |
| **Failed connection** | `LINK_ESTABLISHED` with an error status was counted as connected: `BmsCore_SetConnected(true)` with no link and no `LINK_TERMINATED` to follow, so low power stayed blocked. **Fixed** (`3_BLE/app_peripheral.c`) | Fixed; Not verified on hardware |
| Disconnect | `BmsTelemetry_LinkTerminated`: drops that link's pending command, clears its CCC, resets the stream, counts the reason | Verified |
| GATT writes | Exact length per command checked before queuing; no long writes; one command at a time (`ATT_ERR_INSUFFICIENT_RESOURCES` otherwise); copy bounded by `BMS_TLM_CMD_MAX` | Verified |
| GATT reads | 0xFFF4 value has no read permission; callback still bounds the copy by `maxLen` | Verified |
| Notifications | Exactly 20 bytes allocated (`GATT_bm_alloc`), buffer freed on refusal, 3 attempts per frame, failures counted and flagged | Verified |
| Buffer overflow | Every frame writer stays within 20 bytes (offsets checked against layouts); `_Static_assert`s on frame length, single connection, log record and config write sizes | Verified |
| Race conditions | GATT callback and service both run in the BLE task; the ISR only posts (with a pending gate); seqlock for readings | Verified |
| Stale data | One snapshot per cell set; receivers match the set sequence | Verified |
| Dynamic memory | None in the application; stack buffers only via `GATT_bm_alloc`/`GATT_bm_free` | Verified |
| **Stalled link** | Missing: a link that stays connected while every notification is refused (the old tracker's wedge) was never dropped — refusals were only counted. **Added** `3_BLE/bms_link_guard.h`: 10 s stale → terminate, then a local immediate disconnect every 10 s; counters in 0xAD [12..14] | Implemented, host-tested (mutation-checked); Not verified on hardware |
| BLE task hang / stack wedge that ignores the disconnect | **Added in 0.6.0** (`7_Recovery/bms_recovery.h`): hardware watchdog 20 s fed by the BLE service; MCU reset for a link still present after 70 s of refusals and three disconnect attempts | Implemented, host-tested; Not verified on hardware |
| Reset reason | Raw PMCTL register in 0xA8 (decoded by the dashboard) and, since 0.6.0, the firmware's own reason in 0xAD [15..18] (`.TI.noinit` record) | Implemented; Not verified on hardware |
| Stack asserts / HCI hardware errors | TI example spun forever (board dead until power cycle); since 0.6.0 recorded and reset, as TI recommends for production | Implemented; Not verified on hardware |
| Connection loss detection | Supervision timeout (stack) + stalled-link guard | Partially verified |

## 2. Dashboard (`tools/bms_dashboard`) against the firmware

Every decoder was compared byte by byte with the frame writer. Offsets, widths, signedness, scaling and units all match; `test_dashboard.py` also cross-checks the log record, advert and config record by compiling the C side.

| BMS parameter | Firmware source | Frame / bytes | Dashboard field | Status |
|---|---|---|---|---|
| Cell voltages (14) | `BmsAfe_Reading.channelMv[]` via `cellMap` | 0xA1 [2..17], 0xA2 [2..13], uint16 mV | Live → Cell voltages (0 mV now shown red) | Verified |
| Pack voltage | `reading.packMv` (PACK pin, 0x36) | 0xA1 [18..19], uint16 10 mV | Live → Pack voltage | Verified |
| Pack current | none (no shunt read) | 0xA7 [14..15] simulated from the RTC | Live → "Simulated current" | Verified as simulated; real current **Not implemented** |
| Temperatures | `reading.ntcDc[6]`, `reading.dieTempDc` | 0xAA [2..13] int16 0.1 °C + mask [14]; 0xA2 [14..15] | Live → Thermistors (open/short/disabled), AFE die | Verified |
| SOC | `reading.model.socPercent`, `.ready` | 0xA9 [2], [5] | Live → SOC ("Awaiting valid samples" until ready) | Verified |
| SOH | — | — | — | Not implemented |
| Operating mode / charge-discharge | `reading.model.batteryState` (V002 chart, voltage based) | 0xA9 [4] | Live → Battery chart | Verified |
| AFE status words | Battery Status, Alarm Status, Safety A/B/C | 0xA2 [16..19], 0xA3 [2..4] | Live → AFE sleep, Safety status | Verified |
| Protection / faults | `activeAfeFaults`, `latchedAfeFaults` | 0xAB [2..9] | Faults card chips (active red, latched amber) | Verified |
| Peripheral faults | `bmsTlm_faults` + `BmsAfe_FaultBits()` | 0xAA [15] | Board chips | Verified |
| Balancing | — (config fields only, no control) | — | — | Not implemented |
| Thresholds | `bmsTlm_thresholds` | 0xA4/0xA5 | Protection editor (read-back verified after save) | Verified |
| BLE connection status | GAP events | bleak callbacks | Header pill, panels reset | Verified (fake link) |
| Communication errors | `bmsTlm_notifyFails`, disconnects, last reason, stalled-link drops | 0xA7 [16..19], 0xA8 [12..14], 0xAD [12..14] | Recovery card | Verified (decode) |
| Telemetry staleness | — | frame arrival | Recovery → Telemetry ("no frame for N s"); Live → "STALE" after 6 s (new) | Verified |
| Fault log / config / REG2 / clock | see protocol doc | 0xAC, 0xAE, 0xAB, 0xA6 | Log table, Configuration tab, REG2 card, Board clock | Verified |

Hard-coded or simulated values: only the current, which is labelled "Simulated" on both sides. Thermistor TS2 is shown "disabled" by index, matching the firmware's fixed mask 0x3D.

Mismatches found: none in the byte layouts. Dashboard behaviour issues fixed:

1. While still connected, a cell set that stopped updating looked live (only a muted age line changed). The cell panel now says `STALE: … (values below are old)` and dims the voltages after 6 s.
2. A cell reading 0 mV (open wire, or a channel outside the cell map) looked like a normal value. It is now red.

Already correct: all panels are cleared on disconnect (`Dashboard.link_changed` → `LivePanel.reset`); a new connection starts with an empty assembler, so no old or duplicated readings carry over; pending commands fail with "link lost".

Remaining dashboard limits (not changed): no automatic reconnect (manual Connect); the panel always lays out 14 cells.

## 3. Packet size strategy

| Option | Air packets per 20 B frame | Needs | Effect here |
|---|---|---|---|
| **20-byte frames (current)** | 1 LL packet (27-byte PDU) | nothing: works at the default MTU 23 with any central | Each frame is atomic; a 14S cell set is 3 frames over ~0.67 s, kept consistent by one snapshot + set sequence |
| One ~54-byte cell set per notification | 3 LL packets at 27-byte PDUs (L2CAP fragments) | MTU ≥ 57 negotiated by the central; a 57-byte stack buffer per notification | Same air time; set arrives at once; fails on a central that never raises the MTU unless the firmware falls back |
| One ~250-byte notification for everything | 10 LL packets | MTU ≥ 253, DLE (`maxPDUSize` 251) or heavy fragmentation, ~250 B heap per notification | Larger heap spikes on a part already watched for heap; contradicts the deliberate 27-byte PDU setting chosen while chasing the link stall |
| Larger frames + own fragmentation/reassembly | as above | sequence + part numbers + reassembly | Already what the multi-frame answers do |

Need: one 20-byte frame per 333 ms = 60 B/s, i.e. one link-layer packet every third connection event at the preferred 100–130 ms interval. The stack can send several packets per event (`MAX_NUM_PDU` 5), so the link has ample headroom without larger frames. CPU cost is one small notification per tick.

**Decision: keep 20-byte frames.** Larger payloads would not raise useful throughput (the AFE sample rate, not BLE, limits freshness), would make every central negotiate the MTU, would raise peak heap use, and would undo the 27-byte PDU choice made for the link-stall investigation. The consistency that a single packet would give is already provided by the per-set snapshot and sequence (0xA1/A2/A3), part numbers and the ACK sequence (multi-frame answers), and a CRC on fault log records. No protocol change.

Trade-off accepted: multi-frame answers (config record, a full fault log read) pause the cell rotation while they are sent; the dashboard now shows that as STALE instead of hiding it.

## 4. Build and image validation (this branch)

| Check | Result | Status |
|---|---|---|
| Clean build (`gmake clean` + `all`, CCS 21.0 makefile, TI Clang 5.1.1, SDK 9.23.00.27, SysConfig 1.26.4) before and after | 0 errors; same 133 warning lines (SDK sources + `criticalErrorHandler` unused parameters); 1 SysConfig warning (default RNG noise-conditioning key) | Verified |
| HEX vs OUT | `tiarmobjcopy -O ihex basic_ble.out` reproduces `basic_ble.hex` byte for byte | Verified |
| HEX address ranges | data only in 0x00000000–0x0002E3DF (FLASH 0x0–0x72FFF) and 0x4E020000–0x4E0207FF (CCFG); nothing in NVS_SLOT 0x73000–0x75FFF | Verified |
| Host tests (`python tools/hosttest/run.py`, dashboard tests) | all pass, including the new `link_guard.test` | Verified |
| Flashing | not done (by instruction) | Not verified |

Memory effect of the BLE fixes (linker map, before → after):

| Metric | Before (`d9b1ed7`) | After | Change |
|---|---|---|---|
| FLASH used | 0x2E252 (189,010 B) | 0x2E3DA (189,402 B) | +392 B |
| SRAM used (static, incl. 0x4300 RTOS heap) | 0x7274 (29,300 B) | 0x7288 (29,320 B) | +20 B |
| `bms_telemetry.o` code / RW | 3,588 / 396 B | 3,684 / 416 B | +96 / +20 B |
| `app_peripheral.o` code | 156 B | 176 B | +20 B |
| TI stack + BLEAppUtil (terminate / immediate-disconnect paths now linked) | | | about +270 B |
| HEX file | 537,477 B | 538,573 B | |
| OUT file | 3,009,596 B | 3,014,244 B | |

The full memory audit (linker regions vs datasheet, 12 KB NVS sizing, per-module RAM split, optimization) was deferred by the user.

## 5. Hardware checks still needed

* Connect, subscribe and watch 0xA1–0xAB for 30 minutes on the Windows PC and on a phone (nRF Connect): no growth in "Notification failures", "Stalled-link drops" stays 0.
* Force a stall (e.g. suspend the PC's Bluetooth adapter while connected) and confirm a drop request appears in 0xAD and the board advertises again.
* Turn the central off mid-stream: supervision timeout ends the link, advertising resumes, the dashboard clears.
* A failed connection attempt (out of range) followed by no central: the board reaches low power.

## 6. Open decisions and risks

* Resolved in 0.6.0 (user: "resets only when the issue is legitimate"): wedged-link reset, watchdog, assert handling and start-up retry, all listed with their exact conditions in `7_Recovery/bms_recovery.h` and `FIRMWARE_VALIDATION_REPORT.md`.
* Every MCU reset makes the AFE engine re-run CONFIG_UPDATE at boot (protections briefly paused); deliberate resets therefore wait for the engine to be out of CONFIG_UPDATE first.
* Real current, SOH and balancing are not implemented in firmware.
