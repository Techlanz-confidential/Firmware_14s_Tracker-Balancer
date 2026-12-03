# Memory, linker and NVM report

Firmware 0.6.0 (`14_test`), Release build, TI Clang 5.1.1 `-Oz`, `--rom_model`, `-ffunction-sections`. All figures from `Release/basic_ble.map`; nothing estimated where the map has the value.

## 1. Device and linker regions

Device per SysConfig: **CC2340R53RKP**, 512 KB flash at 0x0, 64 KB SRAM at 0x20000000 (`ti_utils_build_linker.cmd.genmap`), 2 KB flash sectors.

| Region | Start | End | Size | Used | Contents | Status |
|---|---|---|---:|---:|---|---|
| FLASH (application) | 0x00000000 | 0x00072FFF | 460 KB | 190,421 B (40.4 %) | vectors, code, const, init tables | Verified |
| NVS_SLOT | 0x00073000 | 0x00075FFF | 12 KB (6 × 2 KB) | reserved (`flashBuf0`, no file bytes) | NVOCMP pages | Verified |
| (not linked) | 0x00076000 | 0x0007FFFF | 40 KB | — | kept free: previous OAD and compact NV stores (`docs/NVM.md`) | Verified |
| SRAM | 0x20000000 | 0x2000FFFF | 64 KB | 29,397 B (44.9 %) | `.ramVecs`, `.bss`, `.data`, `.TI.noinit`, `.stack` (top) | Verified |
| S2RRAM | 0x40098000 | 0x40098FFF | 4 KB | 0 | unused | Verified |
| CCFG | 0x4E020000 | 0x4E0207FF | 2 KB | 2 KB | device configuration (CRC patched post-build) | Verified |

* FLASH ends exactly where the NVS reservation starts; the linker file refuses any other NV geometry (`#error Unexpected 14S-Traker-Main NV geometry`). No section overlaps (the linker reports none; `--warn_sections` is on).
* No bootloader: the image is non-OAD (MCUboot/OAD disabled in SysConfig); vectors at 0x0.
* `.TI.noinit` (12 B at 0x2000008C) holds the reset record: UNINITIALIZED, outside `.bss`, never cleared at boot.
* `tools/check_nvm_layout.py` (run on this build): generated NVS base/size, map regions, both CCS configurations' `NVOCMP_NVPAGES=6`, the ELF NV reservation, and every HEX byte against a fresh `tiarmobjcopy` of the OUT — **all pass; the HEX contains no data in any NV region.**

## 2. Section sizes (SRAM)

| Section | Address | Size | Notes |
|---|---|---:|---|
| `.ramVecs` | 0x20000000 | 140 | RAM vector table |
| `.TI.noinit` | 0x2000008C | 12 | reset record |
| DMA control entries | 0x20000440 | 32 | `.TI.bound` |
| `.bss` | 0x20000460 | 24,886 | includes FreeRTOS heap 17,152 (0x4300) |
| `.data` | 0x20006598 | 3,303 | |
| `.stack` | 0x2000FC00 | 1,024 | main/ISR stack at the top of SRAM |

## 3. Flash and RAM by component

| Component | Code | Const | RAM (static) |
|---|---:|---:|---:|
| TI BLE stack + controller (OneLib, StackWrapper, lib_opt) | 87,822 | 781 | 2,868 |
| TI drivers, driverlib, RCL, RF patches, crypto/ECC | 34,262 | 11,088 | 1,312 |
| FreeRTOS + DPL (incl. heap) | 12,344 | 273 | 19,254 |
| **BMS application** (`bms/`, generated SOC model) | **18,388** | **577** | **1,906** |
| C runtime | 10,032 | 282 | 1,024 |
| NVOCMP (NV driver) | 5,456 | 256 | 677 |
| BLE framework (BLEAppUtil, ICall, config) | 5,532 | 435 | 289 |
| BLE application (`app/`, startup) | 518 | 0 | 113 |
| SysConfig generated | 410 | 3,269 | 1,954 (+12,288 NVS flash reservation counted as RW by the linker) |
| **Total** | **174,764** | **17,702** | 29,397 SRAM |

BLE stack memory vs BLE application vs BMS logic are separated above. The FreeRTOS heap (17,152 B) is shared at run time by the BLE stack's dynamic buffers, ICall and the BLE task stack (1 KB); its run-time split is not in the map. The board reports free and minimum-ever free heap in frame 0xA8 (keep the minimum above 2 KB).

## 4. NVS (12 KB) capacity

NVOCMP needs one spare page for compaction: 5 data pages × (2,048 − 16 header bytes) = **10,160 B** usable before item headers.

| Item (customer NV id) | Payload | Count | With 7-byte item header |
|---|---:|---:|---:|
| Thresholds V1 (read compatibility, only if present) | 30 | 1 | 37 |
| Usage checkpoint (version + CRC16) | 8 | 1 | 15 |
| Thresholds A/B (CRC) | 30 | 2 | 74 |
| Fault log records (CRC16) | 48 | 32 | 1,760 |
| Configuration A/B (sequence + CRC16) | 164 | 2 | 342 |
| **Live set** | | | **2,228** |

BLE stack items: bonding is off, so the stack stores no bond records. **Live data uses ~22 % of the usable 10,160 B; 12 KB is sufficient**, with ~7.9 KB left for superseded copies between compactions.

### Is 12 KB enough for everything we want to store?

Everything the board keeps in flash today is in the table above: fault log, the parameters received over BLE (thresholds via 0x11/0x12, the 152-byte configuration record via 0x19/0x1A, including cell/pack/NTC calibration offsets and the shunt calibration), and the usage counter. The old firmware also stored a flight log and an OCV table, which are not ported yet. Rule used here: keep live data at or below ~60 % of the usable 10,160 B, so NVOCMP has room for superseded copies and compacts rarely.

| What is stored | Live bytes (incl. 7-byte item headers) | Share of 10,160 B | Verdict |
|---|---:|---:|---|
| Today: thresholds, configuration (incl. calibration), usage, 32-record fault log | 2,228 | 22 % | fits easily |
| + flight log as in the old firmware (10 sessions × 29 B) | +360 | 25 % | fits |
| + OCV table (~32 points, CRC; estimate) | +~100 | 26 % | fits |
| + cycle / energy counters (estimate) | +~25 | 26 % | fits |
| Same, with the fault log grown to **64** records | ~4,450 | 44 % | fits |
| Largest fault log within 60 %: about **90 records** of 48 B | ~5,900 | 58 % | limit |
| Old production size: 100 records × 68 B (7,500 B) + the rest | ~8,450 | 83 % | **too tight**: compaction after every ~30 log writes; needs more NV pages |

**Answer: yes, 12 KB is enough for everything stored now and for the planned flight log, OCV table and counters (about a quarter of the usable space). It is not enough for the old production fault log (100 × 68-byte records); up to ~90 of the current 48-byte records fit.** Growing NV beyond 12 KB would mean moving into 0x76000+, where the old firmware's stores are deliberately preserved.

Caution before growing the fault log: its NV item IDs (+4..+35) are followed directly by the configuration slots (+36, +37) in `bms/bms_nv_layout.h`, and IDs must never move (existing boards would read the wrong items). Extra log slots must get new IDs after `BMS_NV_CONFIG_B`.

Write rate and endurance (CC2340R2/R5 data sheet family, SWRS272: 2 KB sectors, 30k erase cycles per bank, 60k for up to 16 designated sectors; this is the closest published table to the R53 and should be confirmed against its own data sheet):

| Case | NV bytes written per day | Page erases per day (all 6 pages) | Per page per year | Years to 30k cycles |
|---|---:|---:|---:|---:|
| Normal (hourly usage checkpoint only) | 360 | ~0.2 | ~12 | > 1000 |
| Worst documented (fault flapping all day: 150 log writes), plus ~1 compaction/day copying the 2.2 KB live set | ~10,800 | ~5.3 | ~320 | ~90 |

Power loss: NVOCMP writes items with their own CRC and recovers half-written compactions at init; thresholds and configuration alternate between two complete records (an interrupted save leaves the older one); fault log records and the usage checkpoint carry CRC16; records are versioned (`version` fields, thresholds V1 compatibility). Status: **Verified by code inspection and host tests; power-cut on hardware Not verified.**

Flashing: a mass erase destroys the NV pages and the older stores at 0x76000+ regardless of the HEX; program with sector-selective erase (see `BMS_TESTER_HANDOVER_GUIDE.md`).

## 5. Stack and heap

| Item | Size | Watermark source | Status |
|---|---:|---|---|
| Main/ISR stack (`.stack`) | 1,024 | debugger only | Not verified at run time |
| BLE task stack (BLEAppUtil) | 1,024 | 0xA8 [10..11] | reported on the board |
| FreeRTOS heap | 17,152 | 0xA8 [2..9] | reported on the board |
| Timer / idle task stacks | `timerStackSize` 0x190 / `idleStackSize` 0x130 | — | SysConfig |
| Stack overflow | `configCHECK_FOR_STACK_OVERFLOW 2` → assert 0x0B → recorded reset | | Verified (code) |

## 6. Optimization

Deferred by the user for this cycle. Candidates are listed in the architecture guide §6; protection, AFE engine, fault log and generated model code are excluded.
