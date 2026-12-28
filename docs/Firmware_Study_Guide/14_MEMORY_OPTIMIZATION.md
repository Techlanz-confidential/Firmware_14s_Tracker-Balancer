# 14. Memory

All values are from the linker map of full Release builds, 12S board, TI Arm Clang 5.1.1, `-Oz -flto`. "Image" is the program without the padding of the update file.

## Result

| Step | Voltage: image | Voltage: SRAM | Current: image | Current: SRAM |
|---|---|---|---|---|
| Before (current = `basic_ble_current_only`) | 215,256 | 33,441 | 211,220 | 33,169 |
| One code base, algorithm chosen when building | 209,188 | 33,140 | 210,344 | 33,268 |
| Task table, 300 ms periods | 209,076 | 33,140 | 210,284 | 33,268 |
| Two copies of the reading removed | 209,080 | 32,840 | 210,320 | 32,972 |
| **Total change** | **-6,176** | **-601** | **-900** | **-197** |
| Free | 20,040 | 4,024 | 18,800 | 3,892 |

The physical SRAM is 36,864 bytes. The update file is always 229,376 bytes: it is filled up to the size of the slot. That is no measure of the program.

The current build first grew by 99 bytes of SRAM although its variables did not: link-time optimization packs small variables of all modules into blocks and packed them less tightly.

## The target of 28 KB was not reached

32,840 bytes are used, 28,672 were wanted: **4,168 bytes are missing**. Where the SRAM goes:

| Bytes | What | Can it shrink? |
|---|---|---|
| 14,592 | FreeRTOS heap: BLE stack, its buffers, task stacks (the BLE task has 2,048) | **only here**, and only after a measurement |
| 2,088 | working memory of ECDSA and ECDH (TI drivers) | no: signature check and radio security |
| 1,024 | interrupt and main stack | not without a measurement |
| 840 + 176 | fault records waiting, open faults | no: the fault log has priority |
| 500 | NVOCMP buffer (TI) | no |
| 480 | 3 frozen fault readings | no |
| 400 + 320 + 180 | FreeRTOS timer task, its queue and control blocks | no: `ClockP` is built on these timers |
| 384 | 16 waiting BLE commands | the app sends bursts of settings |
| 376 + 96 | UART driver and ring buffers | no: DMA and standby handling |
| 344 | configuration, live and staged | no |
| 312 | I2C driver | no |
| 304 | idle task stack | TI's minimum |
| 432 | 3 readings: being built, published, being sent | no, chapter 6 |
| about 4,500 | small variables of the BLE stack and of all modules | |

The heap is the only block that is large enough. Whether 4 KB of it are free is not known: **no value measured on this board exists**. Making it smaller blindly would show up as disconnects or resets with a certain phone. So it was left alone.

### How to find out

1. Flash the build. Connect with the dashboard and let it stream.
2. Read "lowest free heap" (`0xA8` bytes 4..5) after each of these: 1 hour of streaming, reading the whole fault log, 20 connects and disconnects, a complete OAD, a wrong password three times.
3. Take the smallest value ever seen, `F`. Keep 1,536 bytes in reserve.
4. New heap = 14,592 - (F - 1,536), rounded up to 256. Set `heapSize` in [IBIS_Trkr_Main.syscfg](../../IBIS_Trkr_Main.syscfg) and repeat step 2.

The target is reached if `F` is at least 5,704 bytes.

## What was done

**Compile-time selection.** The voltage image no longer contains the coulomb counter, the overcurrent and sensor checks and the calibration table; the current image has no voltage estimator and no LiPo guards. Checked in the map: neither has a symbol of the other's algorithm.

**One reading less.** The AFE engine kept its own published copy, and the core copied it at once. Now the engine writes into the core's snapshot directly. 144 bytes.

**Fault events read in place.** 160 bytes, chapter 12.

**Not done:** smaller fault queue, smaller command queue, less stack. Each would save SRAM and take away a reserve that nobody has measured.

## Reading the map file

`Release/IBIS_Trkr_Main.map` after a build. *Module summary*: how much each file uses. *Section allocation*: every variable with its address. With `-flto` functions of several files are merged, so sizes per file are only a hint; many small variables appear as `.L_MergedGlobals`.
