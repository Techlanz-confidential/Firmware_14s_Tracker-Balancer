# BMS to indicator protocol (version 7)

## Changes from version 6

| What | Version 6 | Version 7 |
| --- | --- | --- |
| Fault flags | 2 bytes at offset 21, own bit order | **4 bytes** at offset 21, the same bit numbers as the BMS, the app and the fault log |
| Flight time | Not sent | 2 bytes at offset 25 |
| Cell voltages | From offset 23 | From offset **27** |
| Message length | 24 + 2N | **28 + 2N** |
| Unknown fault bits | Had to be 0 | The indicator **ignores** them |
| Communication error | None | Bit 31: all three LEDs blink |
| Screens | - | New flight time screen |
| Press counter | Starts at 0 after a BMS power cycle | Starts at 0 each time the BMS switches the display on |

Offsets 1 to 20 are the same as in version 6.

The indicator rejects every other version, without any sign on the display: update the BMS and the
indicator together. **BMS firmware up to 0.6.57 sends version 5.** Version 7 needs a BMS firmware
update too.

## Basics

- The BMS transmits each message to the indicator on a one-way UART line: **9600 baud, 8 data
  bits, no parity, idle high**, into the indicator's **PD6** pin (UART1_RX of the STM8).
  Connect the grounds of both boards. The indicator never answers, so there is no
  acknowledgement (its UART1_TX pin, PD5, idles high and sends nothing).
- The BMS sends with **2 stop bits (8N2)**; the indicator reads 8N1, so the second stop bit is
  spare time between bytes. One byte takes about 1.15 ms, the longest message about 74 ms.
- The BMS sends only **LOAD** messages. [When the BMS sends](#when-the-bms-sends) lists when.
- Send every message in one burst. The indicator starts a new message at the first byte after
  a quiet gap of 33 ms or more; bytes of one message must follow each other within 16 ms.
- Multi-byte values are little-endian (low byte first).
- Units: voltages in 10 mV, temperatures in °C, times in minutes.
- The receive buffer of the indicator must hold **64 bytes** (18 cells).

## One message: LOAD

Every message is a LOAD (type 1). It carries all battery data and the press counter, so each
press shows live values. There are no other message types; the indicator refuses them.

## Press counter

- The counter is byte 3 of every LOAD and belongs to the BMS.
- The BMS switches the indicator's power. The first LOAD after the power comes on sends **0**.
  Each further press sends the previous value **+ 1** (it wraps from 255 to 0). Two quick presses
  can arrive as one LOAD with **+ 2**.
- A LOAD sent again without a new press (a refresh of live values, a changed fault, or a repeat)
  keeps the **same** counter, so the same screen stays and its values update.
- The indicator keeps no count of its own: it shows screen *counter modulo the number of
  screens* of the LOAD it just received.

## LOAD message

Size: 40 / 52 / 56 / 64 bytes for 6 / 12 / 14 / 18 cells, respectively (28 + 2N).

| Offset | Field | Bytes | Value |
| --- | --- | --- | --- |
| 0 | Version | 1 | 7 (wire-protocol version, separate from software version) |
| 1 | Type | 1 | 1 (LOAD) |
| 2 | Length | 1 | Total message length, including CRC |
| 3 | Press counter | 1 | See [Press counter](#press-counter) |
| 4 | Cell count | 1 | 6, 12, 14 or 18 |
| 5 | SOC | 1 | 0 to 100 % |
| 6 | SOH | 1 | 0 to 100 %. **The BMS always sends 100 for now** |
| 7 | Pack voltage | 2 | 0 to 9999; 0xFFFF = not available |
| 9 | Cycle count | 2 | Whole cycles |
| 11 | Max temperature | 1 | Signed; -128 = not available |
| 12 | Min temperature | 1 | Signed; -128 = not available |
| 13 | Cell imbalance | 2 | 0 to 9999; 0xFFFF = not available |
| 15 | Status | 1 | Bit 0 = pack is charging (0 = standby), bit 1 = BLE link is up, bit 2 = firmware update running; bits 3 to 7 must be 0 |
| 16 | Time to full | 2 | Minutes, 0 to 5999 (99 h 59 min); 0xFFFF = not available |
| 18 | Update progress | 1 | 0 to 100; shown while bit 2 of the status is set, 0 otherwise |
| 19 | Software version major | 1 | 0 to 99 |
| 20 | Software version minor | 1 | 0 to 99 |
| 21 | Fault flags | 4 | One bit per fault, see [Faults](#faults); 0 = no fault |
| 25 | Flight time | 2 | Minutes, 0 to 5999; 0xFFFF = not available. **Dummy for now, see below** |
| 27 | Cell voltages | 2 × cell count | 0 to 9999; 0xFFFF = not available |
| 27 + 2N | CRC-8 | 1 | Over every earlier byte |

### Values that are not real yet

The indicator must show what it receives, so nothing changes in it when the real values come.

| Field | What the BMS sends for now |
| --- | --- |
| SOH | Always 100 |
| Flight time | **Dummy: always 83** (shown as 1h 23m). It is not measured. Later: the duration of the last flight |
| Time to full | Always 0xFFFF (shown as --) |
| Firmware update running, update progress | Always 0, also during an update |

The software version is the first two numbers of the BMS firmware version: firmware 0.6.57 sends
0 and 6, shown as **0.6**. It is not a floating-point value: 1 and 10 are shown as 1.10.

## Faults

The fault flags are one unsigned 32-bit value. The bit numbers are those of the BMS firmware
(`2_AFE_Layer/bms_faults.h`) and are **frozen**: a bit is never moved or used for something else.

A set bit means the fault is active **now**. The BMS clears it by itself when the pack has
recovered, so the indicator must not latch it: use only the flags of the last LOAD.

| Bit | Mask | Code | Fault | Group | LED |
| --- | --- | --- | --- | --- | --- |
| 0 | 0x00000001 | COV | Cell overvoltage | Voltage | PD3 |
| 1 | 0x00000002 | CUV | Cell undervoltage | Voltage | PD3 |
| 2 | 0x00000004 | OCC | Charge overcurrent (1) | Current | PD2 |
| 3 | 0x00000008 | OCD | Discharge overcurrent (1) | Current | PD2 |
| 4 | 0x00000010 | POV | Pack overvoltage | Voltage | PD3 |
| 5 | 0x00000020 | PUV | Pack undervoltage | Voltage | PD3 |
| 6 | 0x00000040 | CSF | Current sensor (shunt) fault (1) | Current | PD2 |
| 7 | 0x00000080 | UT | Undertemperature | Temperature | PD4 |
| 8 | 0x00000100 | AFE_HOT | AFE chip too hot | Temperature | PD4 |
| 9 | 0x00000200 | NTC | Thermistor open or shorted | Temperature | PD4 |
| 12 | 0x00001000 | OT | Overtemperature | Temperature | PD4 |
| 13 | 0x00002000 | OW | Open cell wire | Voltage | PD3 |
| 16 | 0x00010000 | SCD | Short circuit in discharge (2) | Current | PD2 |
| 28 | 0x10000000 | AFE_FAIL | AFE internal failure | Communication | All three blink |
| 31 | 0x80000000 | COMM | Communication error: the BMS gets no data from its AFE for 10 s | Communication | All three blink |

(1) Only from a BMS in current sensor mode. A voltage-only BMS always sends 0.

(2) Reserved for later: the BMS has no short circuit protection yet and always sends 0. Put it in
the indicator now, then nothing changes there when it comes.

All other bits are sent as 0 today. **The indicator must ignore them, not refuse the message**, so
that a later BMS can add a fault without a new protocol version.

### LEDs

1. COMM or AFE_FAIL set: PD2, PD3 and PD4 blink together, about half a second on and half a second
   off. This comes before the groups, because the other flags are then old or not reliable.
2. Otherwise an LED is lit while any bit of its group is set in the last LOAD.

The LEDs go off with the rest of the indicator when it sleeps. There is no fault screen.

```c
#define FAULT_GROUP_VOLTAGE     0x00002033UL  /* COV CUV POV PUV OW    -> PD3 */
#define FAULT_GROUP_TEMPERATURE 0x00001380UL  /* UT AFE_HOT NTC OT     -> PD4 */
#define FAULT_GROUP_CURRENT     0x0001004CUL  /* OCC OCD CSF SCD       -> PD2 */
#define FAULT_GROUP_COMM        0x90000000UL  /* AFE_FAIL COMM -> all three blink */

uint32_t faults = (uint32_t)rx[21] | ((uint32_t)rx[22] << 8) |
                  ((uint32_t)rx[23] << 16) | ((uint32_t)rx[24] << 24);
```

### Communication error

While COMM is set, the BMS has no new measurements. It sends pack voltage, imbalance and all cell
voltages as 0xFFFF and both temperatures as -128 (shown as --). SOC is the last known value.

Limit: the indicator is powered by the AFE, and the BMS switches that power through the same
connection. If the display was already on, it stays on and shows the error. If it was off, the BMS
cannot switch it on, so the LEDs stay dark. The app shows the error in both cases.

### From the version 6 bits

| Version 6 | Version 7 |
| --- | --- |
| 0 COV | 0 |
| 1 CUV | 1 |
| 2 POV | 4 |
| 3 PUV | 5 |
| 4 OTC, 5 OTD | 12 OT (the BMS has one overtemperature fault) |
| 6 UTC, 7 UTD | 7 UT (the BMS has one undertemperature fault) |
| 8 HTF | 8 AFE_HOT (nearest match) |
| 9 TR | 9 NTC |
| 10 OCC | 2 |
| 11 OCD | 3 |
| 12 SCD | 16 |
| - | New: 6 CSF, 13 OW, 28 AFE_FAIL, 31 COMM |

## CRC-8

- Polynomial 0x07, start value 0.
- Covers every byte before the CRC byte.

## Screen order

The press counter selects one screen from this list (counter modulo the list length). The list has
8 screens for 6 cells, 9 for 12 cells and 10 for 14 and 18 cells, and one more while an update runs.

1. Firmware update screen, only while an update runs: still gears, a bar filled to the update
   progress and the percentage. Shown while status bit 2 is set, with the progress from offset 18
2. The battery state. While charging (status bit 0): the charging screen, a battery with five
   bars (one bar per started 20 % of SOC; the last bar blinks on and off about every half second)
   and the time left as 1h 25m (-- when not available; 25m below one hour). Otherwise: the
   standby screen, **BATTERY STATE / STANDBY**
3. SOC and pack voltage
4. Cell imbalance
5. Maximum and minimum temperature
6. SOH and cycle count
7. **Flight time** (new), as 1h 23m (-- when not available; 23m below one hour)
8. Cell voltages, six per screen (1 screen for 6S, 2 for 12S, 3 for 14S and 18S)
9. Software version and BLE connectivity: the BMS-supplied major.minor version on the left, a
   Bluetooth badge and CONNECTED or DISCONNECTED (status bit 1) on the right

## When the BMS sends

1. The BMS switches the indicator on for a press of its button, in Storage mode, and while a BMS
   fault (bits 0 to 23) is active and the BMS is awake.
2. It waits 1.8 s for the indicator to boot, then sends the first LOAD. A message sent during the
   boot logo is not received.
3. It sends a LOAD for each press, and one with the same counter as soon as the fault flags change.
4. It repeats the LOAD every 5 s with live values and the same counter.
5. It switches the indicator off 10 s after the last press, unless Storage mode or an active BMS
   fault keeps it on.

## Rules for the BMS

1. Leave a gap of at least the redraw delay before the next message (there is no
   acknowledgement). Start with 150 ms.
2. While the indicator is switched off, do not drive the UART line, neither high nor low.
3. After 30 s without a message the indicator sleeps (display and LEDs off). The next message
   wakes it, but because nothing is acknowledged, that message can be lost while it wakes up.
   Send the same LOAD again (same counter) about 300 ms later; repeating a LOAD is harmless.

## Example message

12 cells, first press, overtemperature active, 52 bytes. Use it to test the receiver.

```text
07 01 34 00 0C 50 64 0D 12 2A 00 48 18 01 00 02
FF FF 00 00 06 00 10 00 00 53 00 81 01 81 01 81
01 82 01 81 01 81 01 81 01 81 01 81 01 81 01 81
01 81 01 F2
```

| Bytes | Meaning |
| --- | --- |
| 07 01 34 00 | Version 7, LOAD, 52 bytes, counter 0 |
| 0C 50 64 | 12 cells, SOC 80 %, SOH 100 % |
| 0D 12 / 2A 00 | Pack 46.21 V / 42 cycles |
| 48 18 / 01 00 | 72 °C and 24 °C / imbalance 10 mV |
| 02 | Standby, BLE link up |
| FF FF 00 | Time to full not available, no update |
| 00 06 | Software 0.6 |
| 00 10 00 00 | Fault flags 0x00001000: bit 12, OT, so PD4 is lit |
| 53 00 | Flight time 83 minutes, shown as 1h 23m |
| 81 01 ... | Cells: 3.85 V, cell 4 is 3.86 V |
| F2 | CRC-8 |

## How to build a message

The builder is `protocol_build.c` and `protocol_build.h`. For version 7 it needs these changes:

- `PB_VERSION` 7, `PB_LOAD_BASE_LENGTH` 28, `PROTOCOL_MAX_LENGTH` 64, first cell at offset 27
- `uint32_t fault_flags` written to offsets 21 to 24, low byte first
- `uint16_t flight_time_min` written to offsets 25 and 26, low byte first

```c
#include "protocol_build.h"

protocol_load_t pack = {0};
uint8_t buffer[PROTOCOL_MAX_LENGTH];
uint8_t length;

pack.cell_count = 12U;
pack.soc_percent = 80U;
pack.soh_percent = 100U;             /* fixed for now */
pack.pack_voltage_cv = 4621U;        /* 46.21 V */
pack.cycle_count = 42U;
pack.temp_max_c = 72;
pack.temp_min_c = 24;
pack.imbalance_cv = 1U;              /* 10 mV */
pack.charging = 0U;                  /* 1 while charging, 0 = standby */
pack.ble_connected = 1U;             /* 1 while the BLE link is up */
pack.ota_active = 0U;                /* 1 while a firmware update runs */
pack.ota_percent = 0U;               /* update progress, 0 to 100 */
pack.sw_version_major = 0U;          /* VERSION screen: 0.6 */
pack.sw_version_minor = 6U;          /* both components must be 0 to 99 */
pack.time_to_full_min = 0xFFFFU;     /* minutes to full, 0xFFFF = unknown */
pack.fault_flags = 0x00001000UL;     /* active faults, one bit each; 0 = none */
pack.flight_time_min = 83U;          /* dummy for now */
/* fill cell_voltage_cv[] the same way */

uint8_t counter = 0U;                /* 0 each time the indicator is switched on */

length = protocol_build_load(&pack, counter, buffer);   /* 0: cell count not allowed */
/* send buffer[0..length-1] on the UART (9600 baud, 8N2) in one burst */

counter++;                                              /* next press */
/* update pack with the current values */
length = protocol_build_load(&pack, counter, buffer);
```
