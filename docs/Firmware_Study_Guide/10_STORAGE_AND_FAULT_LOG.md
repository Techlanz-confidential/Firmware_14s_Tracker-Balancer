# 10. Storage and fault log

## Flash map, 512 KB

| Address | Size | Content | Written by |
|---|---|---|---|
| `0x00000` | 24 KB | MCUboot | factory only |
| `0x06000` | 224 KB | running firmware | MCUboot |
| `0x3E000` | 224 KB | second slot for an update | OAD |
| `0x76000` | 12 KB | settings (TI NVOCMP) | `osal_snv_write()` |
| `0x79000` | 20 KB | fault log, 10 pages | [bms_flash.c](../../5_Storage/bms_flash.c) |
| `0x7E000` | 4 KB | free | |
| `0x7F000` | 4 KB | signing key and its copy | [key_storage.c](../../3_BLE/Security/key_storage.c) |

[check_nvm_layout.py](../../tools/check_nvm_layout.py) compares this map with the linker output of every Release build.

## How flash behaves

- Programming changes a bit from 1 to 0. Back to 1 only by erasing a whole page of 2 KB.
- Erasing wears the page out.
- Power can fail in the middle of either.

All rules below follow from these three facts.

## Settings: two slots

Thresholds and the configuration record exist twice, A and B, each with a sequence number and a CRC. A new version is written into the **older** slot and read back. If the power fails, that slot has a wrong CRC and the other one is still complete.

| Record | File | Versions it can read |
|---|---|---|
| thresholds | [bms_thresholds.c](../../5_Storage/bms_thresholds.c) | 1 .. 6 |
| configuration, 172 bytes | [bms_config.c](../../5_Storage/bms_config.c) | 1 .. 6 |
| usage: time, cycles, progress, SOC | [bms_usage.c](../../5_Storage/bms_usage.c) | 1 .. 3, one slot |
| current calibration table | [bms_current_cal.c](../../5_Storage/bms_current_cal.c) | |

### buildMode in the configuration

Field 39 used to choose the algorithm. Now the build does:

| Stored value | Voltage build | Current build |
|---|---|---|
| 1 | 1 | read as 2 |
| 2 | read as 1 | 2 |
| 0 (very old record) | 1 | 2 |

All other fields stay as they are. The record in flash changes only when somebody saves the next time. Writing the other value over Bluetooth is answered with "out of range".

## The fault log

Header: [bms_fault_log.h](../../5_Storage/bms_fault_log.h). 420 records of 48 bytes, 42 on each page. The oldest page is erased when the ring comes round, so at least 378 are always there.

### One record

| Offset | Bytes | Member | Meaning |
|---|---|---|---|
| 0 | 4 | `seq` | running number |
| 4 | 4 | `epoch` | date and time when it rose, Unix seconds |
| 8 | 2 | `cycle` | cycle count |
| 10 | 1 | `fault` | bit number |
| 11 | 1 | `info` | bits 7..4 format 5, bits 3..0 pack state |
| 12 | 28 | `snap` | only the readings of this kind of fault |
| 40 | 4 | `clearEpoch` | when it ended |
| 44 | 2 | `clearCrc` | CRC over 40..43 |
| 46 | 2 | `crc` | CRC over 0..39 |

`snap` is a **union**: the same 28 bytes are read in different ways.

| Fault | Content of `snap` |
|---|---|
| cell or pack voltage, open wire | `cellMv[14]`, `0xFFFF` for a cell that does not exist |
| overcurrent, current sensor | `currentMa` |
| over- or undertemperature | `ntcDc[6]` |
| AFE chip too hot | `afeDc` |

`info = 0x53`: `0x53 >> 4` = 5 is the format, `0x53 & 0x0F` = 3 is Charge.

### Why two CRCs

The clear time comes later, perhaps hours later. With one CRC over everything the record would need an erase to correct it. With its own CRC the six bytes are simply programmed into cells that are still `0xFF`.

### Rules

| Rule | How |
|---|---|
| no second record while the fault lasts | `flt_open[]` remembers the open records |
| a new record when it comes again | cleared first, so the bit is not in `BmsFaultLog_Tracked()` |
| several faults at once: one record each | `BmsFaultLog_Rise()` loops over the bits |
| the readings of that moment | the core froze them in the same SWI run |
| no record without a date | `WAIT_CLOCK` until the app has set the clock |
| 60 s after the start: transients are dropped | bench and debugger noise |
| a reset during a fault: still one record | an open record goes on if the fault is back within 60 s of measuring |
| wear | 20 records at once, then one every 10 minutes |

If more than 14 faults wait, the further ones are only counted (`lostTotal`).

### Limits to know

- **14 cells.** The record, like the frames `0xA1` and `0xA2`, has room for 14 cells. The 14S board can be configured for up to 16. Cells 15 and 16 would be protected, but not logged and not shown. For such a pack a new record format and a new frame are needed.
- A fault before the clock is set is lost if the board resets before the app connects.
- Bit 9 (thermistor open or short) is shown but not logged.

### A failed write

| Power fails | Afterwards |
|---|---|
| while the 48 bytes are programmed | CRC wrong: the slot is skipped, all others are fine |
| while the clear time is programmed | the record is valid, its clear time counts as "not recorded" |
| while a page is erased | the page is found not blank and erased again |

`faultlog.test` plays all of them on a simulated flash.

## CRC16, worked out

`BmsCrc16()`: CRC-16/CCITT-FALSE, start `0xFFFF`, polynomial `0x1021`. For the one byte `0x01`:

```text
start            FFFF
XOR 01 << 8      FEFF        the byte goes into the upper half
8 times: shift left; if a 1 fell out at the top, XOR 1021
result           F1D1
```

Text `"123456789"` gives `0x29B1`, the published test value. A CRC finds every error of up to 16 neighbouring bits. It is no protection against somebody who wants to change the data.
