# 13. Magic numbers and constants

For each: what it is, where it comes from, what happens if it changes.

## Numbers with a history

| Number | Name | What it is | From | If it changes |
|---|---|---|---|---|
| `2654435761` = `0x9E3779B1` | `CLOCK_CHECK_MULTIPLIER` | 2^32 divided by the golden ratio (1.618...) is 2654435769; this is a prime number next to it. Multiplying by it spreads every bit over the word | mathematics (Knuth's multiplicative hash) | the clock written by the other version counts as invalid once |
| `0xC3C33C3C` | `CLOCK_CHECK_SEED` | pattern for the XOR, `1100 0011 ... 0011 1100`: as many ones as zeros | chosen | same |
| `0xB5E7C0DE` | `CLOCK_MAGIC` | "a complete clock is here" | chosen; hard to get by chance | same |
| `0x52545259` | `STARTUP_RETRY_MARKER` | the letters `RTRY` in ASCII: 52 = R, 54 = T, 52 = R, 59 = Y | chosen, readable in the debugger | a start-up retry could happen twice |
| `0x5A5AA5A5` | | was the marker of the reset history; not in the code any more | | |
| `0x20007000` | linker script | SRAM the bootloader never touches | bootloader's memory map | the clock is lost at an update |
| `0x7695` | `AFE_DEVICE_NUMBER` | a BQ76952 answers with its own number | TRM | the AFE is refused |
| `0x4B455953` | `KEY_STORE_MAGIC` | the letters `KEYS` | chosen | stored signing keys are not found |

## Time

| Number | Name | Derivation |
|---|---|---|
| 125 | `BMS_SCHED_RTC_TICKS_PER_MS` | the RTC counts in 8 us: 1000 us / 8 us = 125 |
| 32768 | `LF_CLOCK_HZ` | 2^15 Hz, the usual watch crystal: a 15-bit counter overflows once a second |
| 20000 | `WATCHDOG_TIMEOUT_MS` | longer than any flash work and ten Sleep periods (2 s each) |
| 655360 | `RELOAD_TICKS` | 20 x 32768 |
| 10 | `BMS_CORE_TICK_MS` | the core counts all its times in this unit: 100 ticks = 1 s |
| `0xFFFFFFFFFFFF` | `BMS_SCHED_RTC_MASK_48` | 48 ones: the width of the RTC counter |
| 253402300799 | in `bms_usage.c` | 31 December 9999, 23:59:59, in Unix seconds |

## The AFE's units

| Number | Meaning |
|---|---|
| 506 | 50.6 mV, the step of the COV and CUV limits, times 10 to stay with integers |
| 33 and 16 | 3.3 ms, the step of the delays, and half a step to round. Minus 2, because the AFE adds 6.6 ms |
| 2731 | 273.1 K = 0 degC in 0.1 K |
| 7.5684 | CC Gain x mOhm. TI's manual gives 7.4768; this board uses a trimmed value (comment in `bq76952_sm.c`) |
| 298261.6178 | Capacity Gain / CC Gain, TRM 13.2.2 |
| 505 | rounds up: `(x + 505) / 506` |

Integer rounding: `(1003 + 5) / 10` = 100 rounds to the nearest; `(1003 + 9) / 10` = 101 always rounds up.

## Register masks

| Mask | Register | Bits |
|---|---|---|
| `0x0C` | Enabled Protections A, voltage build | 3 COV, 2 CUV |
| `0x7C` | Enabled Protections A, current build | 6 OCD2, 5 OCD1, 4 OCC, 3 COV, 2 CUV. Bit 7, SCD, is 0 |
| `0x40` | Enabled Protections B | 6 OTINT, the chip's own temperature |
| `0xC3FF`, `0xCFFF` | Vcell Mode | the cell inputs in use, chapter 6 |
| `0x2990` | Power Config | default `0x2982` with the slower cell scan |
| `0x0B`, `0x07` | pin configuration | the pin is a thermistor input: `0x07` for TS1, `0x0B` for the others |

### Working with bits

```c
flags |= (1u << 3);              /* set bit 3        0101 0000 -> 0101 1000 */
flags &= ~(1u << 3);             /* clear bit 3                             */
if ((flags & (1u << 3)) != 0u)   /* is bit 3 set?                           */
code = (reg >> 4) & 0x0Fu;       /* bits 7..4 as a number  0x53 -> 5        */
```

## Protocol numbers: never change

Frame types `0xA1 .. 0xB7`, commands `0x10 .. 0x24`, UUIDs, fault bits, the advertising format 5 and the build numbers 1 and 2 are a contract with the app. Their meaning is in chapter 9 and in [BLE_APP_COMMANDS.md](../BLE_APP_COMMANDS.md).

## Six kinds of checks

| Check | Size | Finds | Used for |
|---|---|---|---|
| 8-bit sum, inverted | 1 byte | one wrong bit; not two bytes swapped | AFE transfers (TI's rule) |
| CRC-8, polynomial `0x07` | 1 byte | any error of up to 8 neighbouring bits | display messages; `"123456789"` gives `0xF4` |
| CRC-16, `0x1021` | 2 bytes | the same up to 16 bits | records in flash; gives `0x29B1` |
| CRC-32 | 4 bytes | the same up to 32 bits | key store |
| multiplicative check | 4 bytes | random memory content | clock in SRAM |
| SHA-256 with ECDSA P-256 | 32 + 64 bytes | **intended** changes, too | firmware images and new keys |

The first five find accidents. Anybody can calculate them for changed data. Only the signature needs a secret, the private key, which is not in the firmware and not in this repository.

`0x07` as a polynomial means x^8 + x^2 + x + 1: bits 2, 1 and 0 are set, and the highest power is not written.
