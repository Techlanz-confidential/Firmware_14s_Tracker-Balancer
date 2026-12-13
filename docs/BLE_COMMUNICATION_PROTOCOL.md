# BLE communication protocol (protocol 10, branches VWL_Curr_1 and VWL_Vtg_1)

Both builds speak this protocol. They differ only where marked **current build** (`VWL_Curr_1`, build variant 2: current-based SOC and state chart, hardware OCC/OCD, shunt calibration) or **voltage build** (`VWL_Vtg_1`, build variant 1: voltage-only SOC and state chart).

Firmware: `3_BLE/bms_telemetry.c` (layouts are also the comment block in `3_BLE/bms_telemetry.h`).
Dashboard: `tools/bms_dashboard/` (`protocol.py` + `tools/bms_compact_cli.py` `decode`).
Everything is little endian. All notifications are exactly 20 bytes.

## GATT

| Item | UUID | Properties | Notes |
|---|---|---|---|
| BMS service | 0xFFF0 | primary | also in the advertising data |
| Commands | 0xFFF3 | write (with response) | 4 bytes, except 0x13 (9) and 0x19 (4 + n, n ≤ 16); no long writes |
| Frames | 0xFFF4 | notify | 20-byte frames; CCC enables them |
| Device Information | 0x180A | read | TI service |

One central at a time (`MAX_NUM_BLE_CONNS == 1`, asserted at compile time). No bonding.

## Link parameters

| Parameter | Value | Where |
|---|---|---|
| LL PDU size | 27 bytes (no Data Length Extension) | `basic_ble.syscfg` `ble.maxPDUSize` |
| ATT MTU | 23 (default); the firmware never needs more | each frame allocates exactly 20 bytes (`GATT_bm_alloc`) |
| Preferred interval | 100–130 ms (scan response) | central decides |
| Peripheral latency | 0 only; requests with latency are refused | `3_BLE/app_connection.c` |
| PHY | stack default | not forced |

20 payload + 3 ATT + 4 L2CAP = 27 bytes: one frame is exactly one link-layer packet.

## Timing

The BLE task services the stream every 333 ms (`BMS_TLM_PERIOD_MS`, ClockP → `BLEAppUtil_invokeFunctionNoData`), 2 s in low power (no central). Each pass sends at most one frame, chosen by priority:

1. 0xA6 ACK (a command is waiting)
2. 0xAE config parts → 0xAD INFO → 0xAC log parts → 0xA4/0xA5 thresholds (each only after its command)
3. Firmware 0.6.6 repeats `A1 A2 A3 AF B0 A7`. The first A7 after subscription and every fourth A7 thereafter are followed by `A8 A9 AA AB B1`.

A complete cell set normally arrives every 2.0 s, or 3.67 s when the five extra pages run. The dashboard advances MCU uptime locally between pages, so it ticks every second. Command replies and retries take additional slots. The dashboard loads historical records when the Faults and recovery tab opens. Older firmware retains its original rotation.

A refused notification is retried with the same bytes on the next two passes, then dropped (`BMS_TLM_TX_ATTEMPTS`), counted in 0xA7 [16..19] and flagged in 0xAA [15] bit 2/6.

## Consistency rules (framing)

* Byte 0 = frame type, byte 1 = set sequence. 0xA1/0xA2/0xA3 of one set carry the same sequence and come from **one** seqlocked snapshot (`BmsCore_GetReading` at the set's first frame). A receiver shows a cell set only when 0xA1, 0xA2 and 0xA3 with the same sequence have arrived in that order; anything else is discarded (`bms_compact_cli.decode`, `cells_complete`).
* 0xA9/0xAA/0xAB carry the AFE sample cycle they describe.
* Multi-frame answers (0xA4/0xA5, 0xAE parts, 0xAC parts) carry the sequence of their ACK and are sent back to back; the dashboard accepts only parts with that sequence and an expected part number (`link.py` `_read_pages`, `protocol.LogAssembler`). The fault log record also has its own CRC16.
* Transport integrity is the link layer's CRC24 + acknowledged retransmission; notifications are delivered in order within a connection, so the protocol carries no checksum of its own.

## Frames (0xFFF4)

| Type | Name | Bytes |
|---|---|---|
| 0xA1 | CELLS_A | [2..17] cells 1..8 uint16 mV (0 = open wire / unmapped), [18..19] stack uint16 10 mV |
| 0xA2 | CELLS_B | [2..13] cells 9..14 uint16 mV, [14..15] die temp int16 0.1 °C, [16..17] Battery Status, [18..19] Alarm Status |
| 0xA3 | STATUS | [2..4] Safety Status A/B/C, [5] AFE engine state, [6] last error, [7] config flags (bit0 applied, bit1 verified), [8..9] applied thresholds CRC, [10..11] stored CRC, [12] thresholds source, [13] I2C reopens, [14..15] failed reads, [16..19] uptime s |
| 0xA4 | THR_A | [2..19] threshold fields 0..8 |
| 0xA5 | THR_B | voltage build: [2..7] threshold fields 9..11; current build: [2..19] fields 9..17 (12..17 HW OCC/OCD1/OCD2) |
| 0xB5 | THR_C | [2..13] Pack OV/UV threshold fields 18..23 (protocol 10+, `0x10` ACK[4] = 3) |
| 0xA6 | ACK | [2] command, [3] result, [4..19] command-specific (below) |
| 0xA7 | HEALTH | [2..5] uptime ms, [6..9] AFE cycles, [10..13] peak SWI µs, [14..15] pack current from AFE CC3 (read every 100 ms cycle on the current build, every 1 s on the voltage build), int16 10 mA, + charging, 0x8000 not measured yet, [16..19] refused notifications |
| 0xAF | CELL_STATS | DASTATUS5 [2..3] max and [4..5] min int16 mV, [6..7] delta uint16 mV, [8..11] sum uint32 mV, [12..15] source cycle. Byte 16 flags mark an available AFE reading (bit 0), verified cell map (bit 1) and charger balance-lead skew corrected (bit 2): max, min and delta then come from the corrected cells instead of DASTATUS5. Bytes 17..19 are 0. |
| 0xB0 | MODEL INPUTS | Same cell snapshot as A1..A3. Little-endian binary32 [2..5] mean cell V, [6..9] median passed to V003 in V, [10..13] slope consumed by V002 in V/s. [14..15] chart voltage in 100 µV units, [16..17] interval between valid steps in 10 ms ticks (0 on first step, saturates at 65535). Byte 18 contains chart state in the low nibble, warm-up complete in bit 6 and valid inputs in bit 7. With bit 7 clear, ignore input values and interval. Byte 19 retains the most recent Charge → Standby cause since boot (0 none, 1 exit counter reached, 2 falling slope present at exit). |
| 0xB1 | MODEL CYCLES | Slow page after 0xAB. Little-endian binary32 [2..5] MATLAB V003 `Vxx_asw_cycle_count` (starts at 1, held in RAM by the model, so it restarts at each boot), [6..9] its capacity sum (+0.25 per SOC % change; a cycle is counted at 2 × Ah = 50). [10..13] valid model steps since boot, [14..17] AFE cycle of the snapshot, [18] V003 cycle_count chart state (1 summing, 2 reset, 0 not yet run), [19] bit 0 most recent model step valid. |
| 0xB3 | BENCH | [2..5] cumulative positive SOC points, [6..7] CC3 Current int16 userA, [8] userA unit (0 not read yet, 1..4 = 0.1, 1, 10, 100 mA), [9] DIO23 level |
| 0xB4 | CURRENTS | Slow page after 0xB3 (diagnostics, protocol 7: CC3 only; CC1 and CC2 are no longer read). Little-endian: [2..3] CC3 Current int16 userA (DASTATUS5 0x0075 bytes 20..21); [4..7] CC3 counts int32 (bytes 28..31, raw coulomb counter, no gain or offset, ~29.56 nV per count across SRP-SRN); [8] userA unit 1..4 = 0.1, 1, 10, 100 mA (0 unknown); [9..10] uint16 shunt in µΩ the firmware computed CC Gain from (the calibrated shunt on the current build); [11] AFE cycles since DASTATUS5 was read (0xFF not yet); [12..19] zero. Amps from counts = counts × 0.02956 µV / shunt µΩ. |
| 0xA8 | MEMORY | [2..5] free heap, [6..9] minimum free heap, [10..11] BLE task stack minimum free bytes, [12..13] disconnects since boot, [14] last GAP reason, [15] usage storage status, [16..19] PMCTL reset reason |
| 0xA9 | MODEL | [2] SOC %, [3] estimator state, [4] chart state, [5] ready, [6..9] sample cycle, [10..13] ALERT edges, [14..15] SW1 held s, [16..19] usage s |
| 0xAA | NTC | [2..13] six int16 0.1 °C (TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG), [14] measured mask (0x3D: all but TS2), [15] peripheral faults (low nibble active, high latched: AFE retry, I2C recovery, BLE notify error, usage storage), [16..19] sample cycle |
| 0xAB | FAULT MAP | [2..5] active, [6..9] latched, [10..13] sample cycle, [14] REG2 outcome, [15] REG2 commanded, [16] REG12 Config, [17] last REG12_CONTROL, [18..19] fault log newest sequence (low 16) |
| 0xAC | LOG | [2] age, [3] part 0..2 (0x80 = missing/damaged), [4..19] 16 record bytes |
| 0xAD | INFO | [2..3] adverts published, [4..5] refused, [6..7] re-enabled, [8] last refusal status, [9] attached, [10] advertising format, [11] fault log depth, **[12..13] stalled-link disconnect requests since boot, [14] status of the last one (0xFF none); [15] last self-reset source (0 none, 1 stack assert, 2 wedged link, 3 start-up failure), [16] code, [17] sub, [18] minutes it had run; [19] 0x80 fields present, bit 0 watchdog armed** |
| 0xAE | CONFIG | [2] 0 live / 1 staged, [3] part 0..9, [4..19] record bytes (password bytes always 0) |

Threshold field ids: 0 covTripMv, 1 covClearMv, 2 cuvTripMv, 3 cuvClearMv, 4 covDelayMs, 5 cuvDelayMs, 6 fullChargeMv, 7 otTripDc, 8 otClearDc, 9 utTripDc, 10 utClearDc (7..10 signed), 11 cellMap; 18 packOvTrip10mV, 19 packOvClear10mV, 20 packUvTrip10mV, 21 packUvClear10mV, 22 packOvDelayMs, 23 packUvDelayMs.

## Commands (0xFFF3)

| Command | Bytes | Answer |
|---|---|---|
| 0x10 read thresholds | `10 00 00 00` | ACK (`[4] = 3` on protocol 10+), then 0xA4, 0xA5, 0xB5 |
| 0x11 set threshold | `11 id lo hi` | ACK = whole set validated and staged (7 outside Standby); stored, applied and verified in Configuration confirmation; read 0x10 to see it |
| 0x12 defaults | `12 00 00 00` | ACK = staged (7 outside Standby); applied like 0x11 |
| 0x13 set clock | `13` + uint64 Unix s | ACK [4..11] = clock |
| 0x14 read clock | `14 00 00 00` | ACK [4..11] = clock (0 = not synchronized) |
| 0x15 REG2 | `15 s 00 00` (s 0 off, 1 on) | ACK = queued; outcome in 0xAB; firmware 0.6.3 times out manual ON after 10 s and parks TX before OFF |
| 0x16 fault log | `16 age 00 00` (0..43, 0xFF summary; firmware up to 0.6.1: 0..31) | ACK [4..19] summary, then three 0xAC |
| 0x17 info | `17 00 00 00` | ACK [4..19] firmware/protocol/AFE, then 0xAD |
| 0x18 config read | `18 w 00 00` (0 live, 1 staged, 0xFF summary) | ACK [4..19] status, then ten 0xAE |
| 0x19 config field | `19 f i n data[n]` | ACK (7 outside Standby) |
| 0x1A commit | `1A 1 0 0` submit / `1A 0 0 0` discard | ACK (submit: 7 outside Standby); stored in Configuration confirmation, outcome in 0x18 status; discard also drops a staged threshold |
| 0x1D find my battery | `1D 01 00 00` start / `1D 00 00 00` stop | ACK 0 (3 for any other value). Start switches REG2 (+3.3V_LOAD) on and sounds the buzzer for 10 s; a new start restarts the 10 s. Allowed in every state |

Configuration writes (0x11, 0x12, 0x19, 0x1A submit) are accepted only while the chart is in Standby (0xA9 [4] = 0) and the AFE is ready. A staged change asks the chart for Configuration confirmation (state 5); with `BMS_CFG_REQUIRE_SW1_CONFIRM` 0 (default) the firmware supplies the 3 s confirmation itself, with 1 a 3 s SW1 hold is needed. The chart only enters state 5 from Standby, so nothing is written while charging or discharging. The change is stored and applied during the 3 s in state 5; a staged change is dropped on disconnect or after 12 s without confirmation.

ACK results: 0 ok, 1 bad length, 2 bad id, 3 out of range, 4 NVM write failed, 5 unknown command, 6 not writable in this build, 7 not now (the BMS is not in Standby, or nothing is staged). Only one command is held at a time; a second write before its ACK is refused with ATT "insufficient resources" (the dashboard serializes commands with a lock).

## Advertising

Advertising data (29 of 31 bytes): flags, 16-bit UUID 0xFFF0, manufacturer data (company 0xFFFF, development id) with an 18-byte payload, little endian (`3_BLE/bms_advertise.h`):

| Byte | Meaning |
|---|---|
| [0] | format version: 4 (format 3 was 17 bytes without [17]; format 2 was 16 bytes without [16..17]) |
| [1] | bits 3..0 chart state (12 = Storage, 15 unknown), bit 4 fault active (includes Pack OV/UV), bit 5 REG2 commanded, bit 6 AFE not measuring, bit 7 measurements present |
| [2] | SOC %, 0xFF until ready |
| [3..4] | stack, 10 mV |
| [5..6] | current, 10 mA signed, 0x8000 not measured |
| [7], [8] | coldest and hottest measured NTC, °C signed, 0x80 unknown |
| [9..10], [11..12] | lowest and highest used cell, mV |
| [13..14] | active fault map bits 0..15 (bit 4 Pack OV, bit 5 Pack UV) |
| [15] | peripheral fault byte (as 0xAA [15]) |
| [16] | **build variant**: 1 = voltage build (`VWL_Vtg_1`, `BMS_BUILD_VARIANT_VOLTAGE`), 2 = current build (`VWL_Curr_1`, prod_currsense) |
| [17] | **product ID** (`BMS_PRODUCT_ID`): 1 = `IBIS`, 2 = `Falcon`, 3 = `Merlin` |

Interval: 100 ms while awake, 1285 ms in low power (chart Sleep, no central). The board stays connectable in Sleep.

## Sleep, wake on connection and find my battery

* **Sleep** is the chart's state 11: from Standby after 120 s with no central and no balancing. The core then runs in low power: AFE SLEEP allowed, one AFE reading every 2 s on a one-shot timer, ALERT parked (voltage build) or armed for wake (current build), slow advertising, telemetry and scheduler at 2 s.
* **Wake on connection**: a central connecting while in low power (no button needed) leaves low power at once (`BmsCore_SetConnected` posts the core SWI) and the telemetry/scheduler pacing goes back to 100 ms in the connection handler (`BmsTelemetry_LinkUp`), so the first frames arrive without waiting for the 2 s pace. The chart leaves Sleep on its next step (`ble_conn`).
* **Find my battery**: that connection from low power also starts a find (source 2); while connected, command 0x1D starts or stops one (source 1). A find requests REG2 on and calls `BmsBuzzer_Start()` only once the AFE reports REG2 on; it ends after 10 s (`6_SOC_Indicator/bms_find.c`). REG2 also powers the SOC display, so with the display compiled in a find shares the display's 10 s REG2 session. The buzzer pattern (`6_SOC_Indicator/bms_buzzer.c`, DIO7 → Q4 → J14) is still an empty hook.

## Faults in Sleep

**Current build:** ALERT stays armed in low power. The AFE's SRP/SRN wake comparator (500 mA) or a new protection alert pulls ALERT low, which wakes the MCU at once and the chart to Standby (as an SW1 press); the chart's own timer returns it to Sleep.

**Voltage build:** the AFE's own protections keep running in its SLEEP mode (comparator protections at full speed, voltage and temperature every 5 s), and a fault takes the AFE out of SLEEP. The MCU, with ALERT parked, sees it at its next 2 s reading and acts in that cycle (DIO23 cut-off, fault log, advertising fault bits). A **new** charge-side fault (COV/COVL, OCC, OTC: the DIO23 set) also wakes the chart from Sleep to Standby once, like an SW1 press, so the advertising goes fast; with no other activity the chart's 120 s Standby timer returns it to Sleep even if the fault is still active. The same fault never wakes it again until it has cleared. Undervoltage and discharge faults never wake the board.

## Storage and passive balancing

Passive balancing uses the BQ76952's host-controlled balancing (TRM SLUUBY2B §10.1, SLUAA81): the core writes `CB_ACTIVE_CELLS` (0x0083) and refreshes it before the 20 s Cell Balance Interval; without a refresh the AFE stops by itself. Balancing Configuration (0x9335) is 0x00: host commands only, never in AFE SLEEP. The core balances **only while awake** (AFE in NORMAL mode) and only in two places:

| Where | Starts | Bleeds | Ends |
|---|---|---|---|
| **Standby levelling** (chart 0) | cell spread ≥ balStartMv (default 50) for 1 s, lowest cell > balMinCellMv (3400) | up to 2 highest non-adjacent cells above lowest + balStopMv | spread ≤ balStopMv (20, at least 5); also at once on any state change, low power, fault, temperature outside 10..60 °C, DIO23 cut-off or a cell ≥ 4250 mV |
| **Storage** (reported as state 12) | chart Sleep for autoStorageMinutes, no central, a cell > max(storageMv, balMinCellMv) + 10 mV | up to 4 highest non-adjacent cells above that target | see below |

While levelling, the chart's `pas_bal_en` input holds it in Standby, so the board does not go to Sleep mid-bleed. Charge and Discharge never balance.

Cell picking (both modes): highest first, never two neighbouring cells. A cell that is bleeding keeps its slot until it reaches its stop level or another cell is more than 10 mV higher, so measurement noise never swaps cells. The cap is thermal: each bleeding cell puts ~0.1 W into the AFE (65 mA into ~25 Ω), ~66 °C/W per SLUAA81, so 4 cells ≈ +26 °C on the die. All balancing pauses while the AFE die is ≥ 70 °C and resumes at ≤ 60 °C. With 4 cells the top cell (VC16) reads ~3 mV low while bleeding (35 µA × 20 Ω per bleeding cell).

Storage is a state of its own (`bms_core.c`), like Standby: the board stays awake while it drains (about 65 mA per balanced cell), and goes back to 2 s low power when nothing can be drained (for example too cold). It ends:

* SW1 held 10 s → Standby;
* every cell at or below the target → Standby;
* the chart enters Charge or Discharge (a charger or load) → that state;
* auto-storage set to 0 → Standby.

A connection does not end Storage. Configuration writes are refused in Storage (as outside Standby).

Readings stay valid while balancing (TRM §10.1): the AFE pauses balancing on the cell it measures and its neighbours, and on the top cell during the stack measurement, and stops all balancing for ~20 ms every second for its own COV/CUV checks. A reading overlapping that check can dip by a few mV; the 1 s start confirmation and the start/stop hysteresis absorb it. Balancing current itself (~65 mA per cell) is not measured by CC3 because it flows inside the stack, not through the shunt.

## Recovery

| Situation | Board | Dashboard |
|---|---|---|
| Central gone (radio silent) | Supervision timeout ends the link → `LINK_TERMINATED` → stream reset, CCC cleared, advertising restarted, disconnect counted (0xA8) | bleak disconnect callback → panels cleared, pending commands fail with "link lost" |
| Link up but notifications refused (stack/central wedge) | After 10 s with nothing accepted: `GAP_TerminateLinkReq`; still stale 10 s later and every 10 s after: `HCI_EXT_DisconnectImmedCmd` (`3_BLE/bms_link_guard.h`); counted in 0xAD [12..14]. Still connected after 70 s with terminate + two local disconnects tried: MCU reset (recorded, waits ≤ 30 s for the AFE to leave CONFIG_UPDATE) | "Telemetry: no frame for N s" (red after 3 s), cell panel "STALE" after 6 s; after the reset "Last self-reset: link the stack would not end" |
| BLE stack HAL assert or HCI hardware error (TI: unrecoverable) | `AssertHandler` records the cause and resets | "Last self-reset: BLE stack assert …" |
| BLE task stops (no service pass for 20 s) | hardware watchdog reset | "Reset register: watchdog" |
| BLE start-up fails | one reset; a failing retry stays up | "Last self-reset: BLE start-up failed …" |
| Connection attempt fails (`LINK_ESTABLISHED` with error) | Not counted as connected; advertising restarted | — |
| Frame refused once or twice | Same bytes resent on the next passes | — |
| Command lost (no ACK in 5 s) | — | `CommandError`, user retries |
| Board resets | Reconnect from scratch; set sequence restarts | Manual reconnect (no auto-reconnect) |
