# Memory, linker and NVM report

> Written for older firmware: some names, periods and sizes have changed since 0.6.58. The current description is the [study guide](Firmware_Study_Guide/00_START_HERE.md).

Firmware 0.6.2 (`14_test`), Release build, TI Clang 5.1.1 `-Oz -flto`, `--rom_model`, `-ffunction-sections`. Region and section sizes come from the Release linker map.

## 1. Device and linker regions

Device per SysConfig: **CC2340R53RKP**, 512 KB flash at 0x0, 64 KB SRAM at 0x20000000 (`ti_utils_build_linker.cmd.genmap`), 2 KB flash sectors.

| Region | Start | End | Size | Used | Contents | Status |
|---|---|---|---:|---:|---|---|
| FLASH (application) | 0x00000000 | 0x00072FFF | 460 KB | 169,818 B (36.1 %) | vectors, code, const, init tables | Verified |
| NVS_SLOT | 0x00073000 | 0x00075FFF | 12 KB (6 × 2 KB) | reserved (`flashBuf0`, no file bytes) | NVOCMP pages | Verified |
| (not linked) | 0x00076000 | 0x0007FFFF | 40 KB | — | kept free: previous OAD and compact NV stores (`docs/NVM.md`) | Verified |
| SRAM | 0x20000000 | 0x2000FFFF | 64 KB | 29,093 B (44.4 %) | `.ramVecs`, `.bss`, `.data`, `.TI.noinit`, `.stack` (top) | Verified |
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
| `.bss` | 0x20000460 | 24,045 | includes FreeRTOS heap 17,152 (0x4300) |
| `.data` | 0x20006250 | 3,840 | |
| `.stack` | 0x2000FC00 | 1,024 | main/ISR stack at the top of SRAM |

## 3. Flash and RAM by component (pre-LTO baseline)

| Component | Code | Const | RAM (static) |
|---|---:|---:|---:|
| TI BLE stack + controller (OneLib, StackWrapper, lib_opt) | 87,822 | 781 | 2,868 |
| TI drivers, driverlib, RCL, RF patches, crypto/ECC | 34,262 | 11,088 | 1,312 |
| FreeRTOS + DPL (incl. heap) | 12,344 | 273 | 19,254 |
| **BMS application** (`bms/`, generated SOC model) | **18,476** | **577** | **1,906** |
| C runtime | 10,032 | 282 | 1,024 |
| NVOCMP (NV driver) | 5,456 | 256 | 677 |
| BLE framework (BLEAppUtil, ICall, config) | 5,532 | 435 | 289 |
| BLE application (`app/`, startup) | 518 | 0 | 113 |
| SysConfig generated | 410 | 3,269 | 1,954 (+12,288 NVS flash reservation counted as RW by the linker) |
| **Total** (const incl. ~760 B of linker init tables) | **174,852** | **17,719** | 29,397 SRAM |

BLE stack memory vs BLE application vs BMS logic are separated above. The FreeRTOS heap (17,152 B) is shared at run time by the BLE stack's dynamic buffers, ICall and the BLE task stack (1 KB); its run-time split is not in the map. The board reports free and minimum-ever free heap in frame 0xA8 (keep the minimum above 2 KB).

## 4. NVS (12 KB) capacity

NVOCMP needs one spare page for compaction: 5 data pages × (2,048 − 16 header bytes) = **10,160 B** usable before item headers.

| Item (customer NV id) | Payload | Count | With 7-byte item header |
|---|---:|---:|---:|
| Thresholds V1 (read compatibility, only if present) | 30 | 1 | 37 |
| Usage checkpoint (version + CRC16) | 8 | 1 | 15 |
| Thresholds A/B (CRC) | 30 | 2 | 74 |
| Fault log records (CRC16) | 48 | 44 | 2,420 |
| Configuration A/B (sequence + CRC16) | 164 | 2 | 342 |
| **Live set** | | | **2,888** |

BLE stack items: bonding is off, so the stack stores no bond records. **Live data uses ~28 % of the usable 10,160 B; 12 KB is sufficient**, with ~7.3 KB left for superseded copies between compactions.

### Is 12 KB enough for everything we want to store?

Everything the board keeps in flash is in the table above: the fault log, the parameters received over BLE (thresholds via 0x11/0x12, the 152-byte configuration record via 0x19/0x1A, including the cell/pack/NTC calibration offsets and the shunt calibration), and the usage counter. No flight log is planned (user, 2026-12-03). The OCV-to-SOC table is a fixed 21-point table in code (`4_Models/bms/bms_ocv.h`, currently not called: SOC comes from the MATLAB V003 estimator), so it takes no NV. Rule used here: keep live data at or below ~60 % of the usable 10,160 B, so NVOCMP has room for superseded copies and compacts rarely.

| Fault log size (48-byte records) | Live bytes (incl. 7-byte item headers) | Share of 10,160 B | Verdict |
|---|---:|---:|---|
| 32 records (up to firmware 0.6.1) | 2,228 | 22 % | fits |
| **44 records (firmware 0.6.2, user's choice)** | 2,888 | 28 % | fits easily |
| Old production log: 100 records × 68 B (7,500 B) + the rest | ~7,970 | 78 % | too tight: frequent compaction |

**Answer: yes, space is not the limit.** The limit is TI's customer NV ID range: `MAX_NUM_NV_RECORDS` = 50 IDs (fixed in the SDK's `bcomdef.h`; changing it would move every ID range and break stored data). Thresholds, usage and configuration use 6 IDs, so one-record-per-ID allows **44 fault records**, and 0.6.2 uses all of them: **no customer NV ID is left** for new stored items. A larger log would need two records per NV item (a different layout) or the BLE stack's NV ID allocation changed.

The IDs never move: slots 0..31 keep +4..+35, the configuration keeps +36/+37, slots 32..43 are +38..+49 (`5_Storage/bms_nv_layout.h`).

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

Release enables the CCS compiler LTO option. A fresh CCS import generated `-Oz -flto` on every compile command and the link command. The installed SDK 9.23.00.27 CC2340R53 basic_ble example specifies `-Oz`. LTO is a project-level change. [TI Arm Clang 5.1 build guidance](https://software-dl.ti.com/codegen/docs/tiarmclang/rel5_1_0_LTS/compiler_manual/link_time_optimization/building_with_lto.html)

Compared with the 0.6.2 build at `29acd90`, application FLASH fell from 190,525 to 169,818 bytes (20,707 bytes, 10.9%) and static SRAM from 29,397 to 29,093 bytes (304 bytes, 1.0%). Section 3 preserves the original object breakdown because cross-module optimization changes attribution.
