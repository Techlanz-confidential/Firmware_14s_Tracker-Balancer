# 2. Boot and initialization

```mermaid
flowchart TD
    R[Power on or reset] --> ROM[ROM boot code]
    ROM --> MB[MCUboot: check the signature, swap images if one waits]
    MB --> C[C runtime: copy .data from flash, clear .bss, skip .TI.noinit]
    C --> M["main()"]
    M --> A[SystemRecovery_Init: take the kept clock]
    A --> B[Board_init: pins, power driver]
    B --> D[BmsSocDisplay_Start: park the display pin]
    D --> E["appMain(): create the BLE task"]
    E --> F[vTaskStartScheduler: FreeRTOS runs]
    F --> G[BLE stack starts in its own task]
    G --> H["App_StackInitDoneHandler(), once"]
    H --> S1[1 App_InitPersistentStorage]
    S1 --> S2[2 App_InitNonBleHardware]
    S2 --> S3[3 App_InitBleServices]
    S3 --> S4[4 App_InitScheduler]
    S4 --> N[Normal operation]
```

## What the C runtime does before main()

A variable with an initial value (`static bool core_chargeRequested = true;`) needs that value in SRAM. It is stored in flash and copied at every start: section `.data`. A variable without one is set to 0: section `.bss`. One small block, `.TI.noinit`, is left alone on purpose, so that it still holds what the firmware wrote before the reset. After a power loss it holds random bits, therefore everything in it has a check value (chapter 4).

## The four stages

| Stage | Function in [app_main.c](../../1_Init/app_main.c) | What works afterwards |
|---|---|---|
| 1 | `App_InitPersistentStorage` | settings, thresholds, clock, cycles, SOC and fault log are read. Nothing is measured yet |
| 2 | `App_InitNonBleHardware` | **protection**: the 10 ms core runs, the AFE is probed and configured. The 20 s watchdog runs from here and cannot be stopped |
| 3 | `App_InitBleServices` | GATT service, advertising, connections, OAD |
| 4 | `App_InitScheduler` | the periodic tasks of the BLE task |

Protection comes before Bluetooth on purpose. If a radio start fails, the pack is protected already.

DIO23 starts High (SysConfig), so a charger works at once. If the clock or the software interrupt cannot be created, `BmsCore_ApplyCharge()` pulls it Low with the cause `BMS_CORE_CUT_STARTUP`: no protection, no charging.

## First seconds

| Time | Event |
|---|---|
| 0 | `main()` |
| stage 2 | first I2C transfer: `AFE_ST_PROBE` |
| then | write all settings, read all back, `configFlags` becomes 3 |
| +100 ms | cells, stack and status, every 100 ms |
| +1 s | temperatures and safety status, every 1 s |
| 20 readings (2 s) | the SOC is `ready` |
| 60 s | the fault log starts to write; protection has been active all the time |

These times follow from the constants in the code. They have not been measured on a board for this guide.

## If something fails during the start

A failed stage 3 or 4 asks for one reset (`SystemRecovery_RequestReset(true)`). The word `retryMarker` in the kept SRAM remembers it. If the same start fails again, the firmware does **not** reset a second time but goes on without the failed part: a board with a defect then still protects its pack instead of restarting for ever.
