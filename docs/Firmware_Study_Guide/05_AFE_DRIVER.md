# 5. The AFE driver

File: [bq76952_sm.c](../../2_AFE_Layer/bq76952_sm.c). The BQ76952 is a complete measuring computer. We talk to it over I2C at 100 kHz, 7-bit address `0x08`. The reference is TI's technical reference manual SLUUBY2B (TRM).

## Three ways to talk to it

| Way | Used for | On the bus |
|---|---|---|
| Direct command | live values | write 1 register byte, then read 2 .. 32 bytes |
| Subcommand | orders, and larger answers | write the 16-bit number to `0x3E`; poll `0x3E` until it echoes the number; read length `0x61`, data from `0x40`, checksum `0x60` |
| Data memory | settings | address to `0x3E`, data to `0x40`, checksum and length to `0x60` |

Direct reads carry **no checksum**, so one disturbed read can show anything. That is why status words are believed only if they fit together (`Afe_ConfirmStatus`, `Afe_AbsorbSafety`): a safety flag without the AFE's own summary bit is read again, up to two times in a row.

### Example: read the cells

```text
write:  08(W) 14
read:   08(R) 78 0E  7A 0E ...      32 bytes, low byte first
VC1 = 0x0E78 = 3704 mV
```

Low byte first is called **little endian**. `Afe_U16(p)` puts it together: `p[0] | (p[1] << 8)` = `0x78 | 0x0E00`.

### Example: write one setting

Cell overvoltage trip, 4400 mV, data memory `0x9278`, unit 50.6 mV:

```text
code = (4400 x 10 + 505) / 506 = 87        87 x 50.6 = 4402 mV, rounded up on purpose
write 3E 78 92                             address, low byte first
write 40 57                                data 87 = 0x57
write 60 cs 05                             cs = ~(0x78 + 0x92 + 0x57) & 0xFF = ~0x61 = 0x9E, length 4 + 1
```

Rounded up, the AFE never trips too early. The exact limit, 4400 mV to the millivolt, is checked by `bms_core.c`.

## Registers in use

| Address | Name in the code | Content |
|---|---|---|
| `0x02` | `AFE_CMD_SAFETY_ALERT_A` | Safety Alert and Status A, B, C (6 bytes) |
| `0x0A` | | permanent fail alert and status A .. D (8 bytes) |
| `0x12` | `AFE_CMD_BATTERY_STATUS` | sealed, reset, CONFIG_UPDATE, sleep |
| `0x14` | `AFE_CMD_CELL1` | 16 cell voltages, mV |
| `0x34` | `AFE_CMD_STACK` | stack voltage and PACK pin, 10 mV |
| `0x62` | `AFE_CMD_ALARM_STATUS` | latched alarms; write 1 to clear |
| `0x68` | `AFE_CMD_INT_TEMP` | die and thermistor temperatures, 0.1 K |
| `0x0075` | `AFE_SUB_DASTATUS5` | highest and lowest cell, CC3 current and counts |
| `0x0083` | `AFE_SUB_CB_ACTIVE_CELLS` | which cells bleed |
| `0x0090`, `0x0092` | `AFE_SUB_CONFIG_ENTER`, `_EXIT` | open and close CONFIG_UPDATE |
| `0x0098` | `AFE_SUB_REG12_CONTROL` | 5 V and 3.3 V regulators |
| `0x0099`, `0x009A` | `AFE_SUB_SLEEP_ENABLE`, `_DISABLE` | may the AFE sleep? |

All settings are the rows of `afe_writes[]`: address, length, and either a fixed value or an index into `afe_values[]`, which `Afe_EncodeThresholds()` fills from the thresholds.

## State machine

The diagram stands at the top of the source file.

| State | What it does | Ends with |
|---|---|---|
| `PROBE` | device number `0x7695`? sealed? | `CONFIG`; sealed: `WAKE` without settings |
| `CONFIG` | enter CONFIG_UPDATE, write all rows, leave | `VERIFY` |
| `VERIFY` | read every row back, compare | `WAKE`, `configFlags = 3`; a difference: again |
| `WAKE` | allow or forbid AFE sleep | `RUN` |
| `RUN` | one measurement cycle after the other | new settings or an AFE reset: `CONFIG` |
| `REG2` | switch the display's supply | `RUN` |
| `BACKOFF` | wait 100 ms after a failure | the state before |
| `RECOVER` | the BLE task closes and reopens the I2C driver, clocks SCL 9 times to free a held SDA | `PROBE` |

During CONFIG_UPDATE the AFE does not protect. Therefore it is entered only when a setting really changes (`Afe_TryConsumeUnchangedStaged`), left as fast as possible, and closed if a reset found it open.

## Nothing waits

A 32-byte read takes 3 ms. A CPU that waits for it could not do anything else. Instead:

```mermaid
sequenceDiagram
    participant S as core SWI
    participant D as TI I2C driver
    participant A as BQ76952
    S->>D: Afe_Start(): I2C_transfer(), callback mode
    D-->>S: returns at once
    Note over S: SWI ends, the CPU sleeps or runs the BLE task
    D->>A: bytes on the wire, by interrupt
    A-->>D: answer
    D->>S: Afe_I2cCallback(): store the result, post the SWI
    S->>S: Afe_Poll() sees it, Afe_Absorb() converts, the next operation starts
```

Waiting times inside the protocol (10 ms after a subcommand, for example) are a tick number to be reached: `Afe_Reached(tick, afe_waitUntil)`.

## Errors

| What happens | Reaction | Visible as |
|---|---|---|
| no acknowledge (NACK) | BACKOFF 100 ms, the same state again | `lastError` 1, fault bit 24 |
| no completion within 50 ms | cancel; if the cancel does not come back within 20 ms the driver is reopened | `lastError` 2 |
| bus busy, arbitration lost | the same transfer again; not counted as a failure | |
| wrong checksum | the operation counts as failed | `lastError` 6 |
| three failures in a row | RECOVER | fault bit 25 |
| settings do not verify, 3 times | leave CONFIG_UPDATE, measure without them, try again every 30 s | `configFlags` 0 or 1 |
| the AFE was reset (POR bit) | configure again | fault bit 15 |
| no complete cycle for 10 s | `BMS_FAULT_AFE_LOST` | fault bit 31 |

`afe.test` plays each of these against a simulated BQ76952.

## Current gain (current build)

The AFE measures the voltage across the shunt. With a shunt of R mOhm it must multiply by `CC Gain = 7.5684 / R`. For 110 uOhm = 0.110 mOhm this is 68.80. `Afe_FloatBits()` sends it as the four bytes of a 32-bit float. `Capacity Gain` = CC Gain x 298261.6178, fixed by TI.
