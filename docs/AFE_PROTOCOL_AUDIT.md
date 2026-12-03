# BQ76952 engine audit against TI sources (2026-12-03)

Every I2C sequence in `2_AFE_Layer/bq76952_sm.c` checked against:

- **TRM** SLUUBY2B (May 2022), text extracted from the TI PDF: sections 3.1, 6.x pin
  tables, 7.3 SLEEP, 7.6 CONFIG_UPDATE, 9.2 I2C, Table 9-2 timings, 12.2.16/12.2.17,
  13.3.2.
- **TI SLUC701** BQ769x2 examples (`C:\Users\Lenovo\Downloads\sluc701a\sluc701`,
  STM32 I2C and MSP430 I2C).
- **TI MSPM0 SDK** demo `bq769x2_control_i2c` (LP-MSPM0G3507; `BQ769x2_protocol.c`,
  `I2C_communication.c`, from TI's mspm0-sdk GitHub; TI app note SLAAEB3A). Same
  transactions as SLUC701: subcommand read = write 0x3E, 2 ms, read 32 bytes at 0x40 with no
  echo poll or checksum; RAM write with 2 ms gaps; CONFIG_UPDATE with fixed 8 ms waits and
  no status poll; 100 kHz, clock stretching on, no I2C timeouts or error reporting. Its init
  also writes Power Config, REG0 and REG12 and enables FETs, which this tracker never does.
- **TI MSPM0 SDK 2.12.00.08** (user's download `mspm0_sdk_2_12_00_08__all.zip`):
  - `battery_gauge/gauge_level2_bq76952` (LP-MSPM0G3507, TI's BQ76952 gauge example):
    RAM write = 0x3E with address and data, 2 ms, 0x60 checksum and length, 2 ms (same as
    the engine now); subcommand read = 0x3E, 2 ms, 32 bytes at 0x40, no checksum; 4 ms
    after every 2-byte direct read ("success in 100k", a quirk of its blocking MSPM0 I2C
    code, not a TRM requirement; the engine's 32-byte cell burst reads correctly on
    hardware); reads use a STOP and a new START (TRM Figure 9-3), the engine a repeated
    start (Figure 9-2); init sends RESET 0x0012 and writes Power Config, REG0, REG12, FETs,
    balancing — none of which this tracker does (REG1 must never be touched).
  - `demos/bq769x2_TIDA010247` (LP-MSPM0G3519, TI's BMS reference design): polls Battery
    Status CFGUPDATE after entering and after leaving CONFIG_UPDATE (as the engine does);
    waits 2 ms before reading a subcommand reply, "longer than 500us, otherwise, return
    0xFFFFFFFF" (the engine waits at least 10 ms and polls the echo); writes settings only
    in FULLACCESS (the TRM also allows UNSEALED in CONFIG_UPDATE, as the engine does).
- **TI family document** SLUUCF2C (BQ769142 TRM, same subcommand interface).
- **Old firmware** `basic_ble_oad_onchip/MCAL/BQ76952/bq76952.c`, which read this AFE
  on the same bench wiring.
- `docs/porting/BQ76952_REFERENCE_RESEARCH.md` in the old project (LibreSolar and
  others).

The local SimpleLink F3 SDKs (7.10 to 9.23) and the MSPM0 copy shipped with CCS
contain no BQ769x2 code; SLUC701 is TI's reference implementation.

## Result per sequence

| Sequence | Source says | Engine | Status |
|---|---|---|---|
| Subcommand / data-memory read | TRM 3.1: write 0x3E/0x3F; poll 0x3E/0x3F (0xFF while busy) until echoed; read length 0x61; read 0x40 for that length; read checksum 0x60 and verify. "Checksum and length should not be read together unless the buffer has already been read" (auto-increment loads the next block). | Was: 0x60/0x61 read as one word **before** the data, so every data-memory read failed its checksum and the engine never left PROBE (AFE cycles 0 on hardware). Now: 0x61 alone, 0x40, then 0x60 alone into its own byte. | **Fixed** in 0dc3356, confirmed on hardware |
| Read checksum | TRM 3.1: ~(0x3E + 0x3F + buffer bytes), not 0x60/0x61; length = data + 4, 0x24 for a full block | Same; length checked 4 + asked .. 36 | OK |
| RAM write | TRM 3.1 / 13.1; SLUC701 and MSPM0 `BQ769x2_SetRegister`: [0x3E, addr, data], **wait 2 ms**, [0x60, checksum, length] as one word, wait 2 ms; length = data + 4 | Was: trailer written straight after the data (as the old firmware). Now at least 10 ms between them and after | **Fixed** on `afe-ble-audit` |
| Wait after a RAM write / command | Table 9-2: SET_CFGUPDATE ~2000 us, EXIT_CFGUPDATE ~1000 us, REG12_CONTROL ~450 us, SLEEP_* ~500 us. SLUC701 and old firmware wait 2 ms. | Was: "next tick", which can be 0 ms away. Now 2 ticks (at least 10 ms). | **Fixed** on `afe-ble-audit` |
| Command-only subcommand | TRM 3.1: write 0x3E/0x3F only, no checksum/length | Same | OK |
| CONFIG_UPDATE | TRM 7.6: send 0x0090, wait for Battery Status CFGUPDATE, write, send 0x0092. 12.2.16: UNSEALED may write configuration in CONFIG_UPDATE | Polls CFGUPDATE set (20 x 10 ms), writes, exits, polls clear; writes only when UNSEALED or FULLACCESS | OK |
| Direct block reads | TRM 9.2: auto-increment after each byte | Cells 0x14..0x33 in one 32-byte read; Safety 0x02..0x07; PF 0x0A..0x11; temps 0x68..0x79 | OK, readings confirmed on hardware |
| Alarm Status clear | TRM 12.2.17: write 1 to clear | Writes exactly the bits read | OK |
| Battery Status bits | TRM 12.2.16: CFGUPDATE 0, SLEEP_EN 2, POR 3, SEC 9:8, SLEEP 15 | Same | OK |
| Pin configs | TRM Tables 6-4..6-6 | ALERT 0x82 = alarm, active low, open drain; TS1 0x07 = 18K thermistor (cell); TS3/CFETOFF/DFETOFF/DCHG 0x0B = 18K thermistor (report only); TS2 0x00 off | OK |
| I2C | TRM 9.2: up to 400 kHz, address 0x10/0x11 (7-bit 0x08), may clock stretch while fetching; timeouts only with Comm Type 0x1E/0x09 (25-35 ms / 5-20 ms SCL low); 2 s SCL-low reset | 100 kHz, 0x08, 50 ms transfer limit then cancel | OK |
| SLEEP | TRM 7.3: SLEEP_ENABLE 0x0099 / SLEEP_DISABLE 0x009A; protections run; measurements every Sleep:Voltage Time | Same subcommands; 5 s reads in low power | OK |
| REG1 | TRM 6.x: REG12_CONTROL 0x0098 takes the REG12 Config byte; do not change an enabled LDO's voltage in CONFIG_UPDATE. User: REG1 must always stay on. | Never writes REG12 Config, REG0 or Power Config; REG12_CONTROL only 0xDD/0xCD after reading REG1 on at 3.3 V; never sends SHUTDOWN, DEEPSLEEP or RESET; shutdown thresholds and auto-shutdown 0 | OK |
| Busy bus | SDK 9.23 `I2C.c`: in callback mode a BUS_BUSY start keeps the dead transaction and the lock | Bus-busy check before every start; ARB_LOST retried; BUS_BUSY reopens the driver; a cancel that never calls back is closed on the 3rd recovery pass | Fixed in 0dc3356 |
| Boot | Old firmware: clear the bus before opening (reset mid-read leaves SDA held) | Same | Fixed in 0dc3356 |

## BLE and AFE together

| Item | Setting | Why it is safe |
|---|---|---|
| Interrupt priorities | I2C, GPIO, UART2, watchdog Hwi: lowest (~0). I2C driver SWI and BMS SWI: priority 0 (lowest SWI) | The BLE controller's radio interrupts are above all BMS code; BMS work can never delay a radio event |
| BMS SWI length | Longest pass 310 us on hardware (telemetry 0xA7) | Short against BLE connection events; SWIs run in TI's lowest-priority SWI dispatcher interrupt |
| I2C from the SWI | FreeRTOS DPL `SemaphoreP_pend` uses `xSemaphoreTakeFromISR` inside interrupts | Callback-mode `I2C_transferTimeout` with no wait is legal there |
| Tasks | BLE app task priority 1; only the BLE stack, timer and idle tasks otherwise | No other application task competes with BLE |
| Blocking | Bus clear (at most ~1 ms of busy wait) only in the BLE app task, only on boot or recovery | Radio and stack run above it |
| Standby | TI's I2C driver holds DISALLOW_STANDBY only during a transfer and reinitialises after standby; BMS tick is ClockP | MCU sleeps between 10 ms ticks; the forced close releases the constraint of a transfer that never completed |
| Shared data | Seqlock for readings; `HwiP_disable` only around a few fields; volatile flags published after opaque driver calls | No torn readings; nothing holds interrupts off for long |
| Stack and heap | BLE app stack 552 B minimum free; heap 6272 B minimum free (hardware) | Margin today; recheck after features are added |

## Still to confirm on hardware

- "Settings on the AFE: applied, verified" on Faults and recovery (the read fix also
  makes the verify step possible).
- REG12 Config in the REG2 panel shows REG1 on at 3.3 V (0x0D or 0xDD).
- A 30-60 minute connected run: Disconnects and Stalled-link drops stay at 0.
