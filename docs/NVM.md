# Main flash layout

The CC2340R53 has 2 KiB flash erase pages. Main reserves six pages from 0x73000 through 0x75FFF. Both CCS configurations set NVOCMP_NVPAGES to six. The application linker region ends immediately before page zero. The linker rejects a missing or changed Main reservation. Run `python tools/check_nvm_layout.py` on the Release map and HEX after building.

| Image | First NV address | Last NV address | Physical pages |
| --- | --- | --- | --- |
| Previous OAD production map | 0x76000 | 0x7D7FF | 15 |
| Previous compact branches | 0x7D000 | 0x7FFFF | 6 |
| 14S-Traker-Main | 0x73000 | 0x75FFF | 6 |

The two older layouts overlap at 0x7D000 through 0x7D7FF. The old OAD project sets a driver limit of 16 pages, but its map reserves 15. SDK 9.23 clamps the page count to the smaller of the driver limit and the NVS region. Main's reservation matches the driver limit exactly.

NVOCMP owns page rotation and compaction. One page is needed for compaction. Each page has a 4-byte page header and three 4-byte compaction headers. Five data pages therefore provide at most 10,160 bytes before item headers, BLE-owned items, old versions awaiting compaction and packing losses. Actual free space depends on flash contents.

| Main customer item offset | Payload bytes | Purpose |
| --- | ---: | --- |
| +0 | 30 | Read compatibility for V1 thresholds if present in the mounted store |
| +1 | 16 | Usage checkpoint: seconds, cycles, cycle progress, displayed SOC; every 2 min, when the SOC moved by 1 % and when the app disconnects |
| +2 and +3 | 30 each | Alternating CRC-checked thresholds |
| +4 .. +35 | 48 each | Fault log slots 0..31, one record per slot (`5_Storage/bms_fault_log.h`) |
| +36 and +37 | 164 each | Device configuration, two alternating slots with sequence and CRC16 (`5_Storage/bms_config.h`) |
| +38 .. +49 | 48 each | Fault log slots 32..43 (firmware 0.6.2+). These are the last customer IDs: TI's `bcomdef.h` fixes the customer range at `MAX_NUM_NV_RECORDS` = 50 |

The full fault log is 44 x (48 + 7 item header) = 2,420 bytes (32 slots, 1,760 bytes, up to firmware 0.6.1; records written by that firmware at sequence % 32 stay readable after the upgrade and age out as the ring comes round). Each record is one NV write; there is no header item, and the newest record is the valid one with the highest sequence. A token bucket limits writes: two at start, eight at most, one more every 10 minutes, at least 10 s apart. Faults that rise while a write waits are merged into the next record, never dropped. A fault flapping all day costs about 150 writes (about 8 KB of flash).

The four live records together would use 98 payload bytes plus 28 item-header bytes. No pages are dedicated to individual records. The previous OAD firmware used the application NV namespace for its configuration, time, cycles and calibration. Main uses customer items in the BLE namespace. Raw page copies cannot migrate the two formats.

A blank Main store uses defaults and starts usage at zero. Main does not import active settings or usage automatically from either previous physical region. Capture settings and back up the device before changing layouts. Page-selective programming must preserve the old stores; mass erase destroys them regardless of the HEX file. On rollback, the old OAD secondary-image download area can overlap Main, so preserve Main data before using an old OAD updater. Hardware power-cut and upgrade verification remain pending.

## Checking a CCS build

Run `python tools/check_nvm_layout.py` after building Release. For a built Debug configuration use `--build Debug`. The checker compares the generated linker definitions, map, both CCS page-count settings and ELF reservation, then regenerates Intel HEX from the patched OUT with TI objcopy and compares every programmed address and byte. The map counts the uninitialized flashBuf0 reservation as used. Its ELF load segment has zero file bytes. CCFG at 0x4E020000 is a separate initialized device configuration region.

## Signing key store

The dual-image layout has two more reserved pages, written only by a key rotation (`3_BLE/Security/key_storage.c`) and read by MCUboot: `0x7F800` and its copy at `0x7F000`. Each holds the L2 public key in use (80 bytes with sequence and CRC32) and, 0x100 further, the key before it. `0x7E000..0x7EFFF` is free.
