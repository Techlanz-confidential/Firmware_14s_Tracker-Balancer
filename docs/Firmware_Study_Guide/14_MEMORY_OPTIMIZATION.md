# 14. Memory after the explicit battery flow refactor

12S Release, TI ARM Clang 5.1.1, -Oz and -flto. Both builds use the same board and linker layout. Application bytes come from the unpadded binary without .ccfg. SRAM is the linker allocation including the 14,592-byte RTOS heap.

| Mode | Checkpoint SRAM | Now | Change | Checkpoint binary | Now | Change |
|---|---:|---:|---:|---:|---:|---:|
| Voltage | 32,840 | 32,284 | -556 | 209,080 | 209,040 | -40 |
| Current | 32,972 | 32,455 | -517 | 210,320 | 210,500 | +180 |

Three frozen events now occupy 228 bytes instead of 480. Fourteen pending records occupy 616 instead of 840. The final sequence, time and CRC are filled in the existing 48-byte scratch record only after the BLE reader releases it. Scheduler timing uses 56 bytes instead of 96. Linker packing and estimator state also affect the totals.

**Both builds remain above 28 KiB.** To get below 28,672 bytes requires at least 3,613 more bytes in voltage mode and 3,784 in current mode. No heap, stack, queue depth or protection margin was reduced. Observe minimum free heap in 0xA8 bytes 4 and 5 and task and interrupt stack usage under streaming, connection churn, OAD, logging, recovery and standby before sizing those reservations. No hardware high-water measurements were available.

## What remains to measure

The BLE task and dynamic BLE buffers draw from the FreeRTOS heap. The map identifies its reservation but cannot tell how close the product gets to exhausting it. The 1,024-byte interrupt stack is separate. Check the minimum remaining stack during the deepest SWI and IRQ nesting, especially after adding the named 24-byte BatteryInput local. Stack layout depends on inlining.

The voltage binary fell by 40 bytes. The current binary grew by 180 bytes. Neither figure includes OAD slot padding. See the two build modes in [chapter 15](15_BUILD_CONFIGURATION.md).
