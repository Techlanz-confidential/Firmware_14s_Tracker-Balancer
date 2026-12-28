# 7. Protection and faults

## Protection matrix

What is active in which build. "AFE" is the BQ76952 working on its own, "MCU" is `bms_core.c`.

| Protection | Bit | AFE, both builds | MCU, voltage build | MCU, current build | Stops charging | Logged |
|---|---|---|---|---|---|---|
| Cell overvoltage | 0 | COV, 50.6 mV steps | exact, 1 mV | exact, 1 mV | yes | yes |
| Cell undervoltage | 1 | CUV, trip at most 4.05 V | exact, 1 mV | exact, 1 mV | no | yes |
| Charge overcurrent | 2 | **current build only**: OCC, 2 mV steps | - | exact limit, two readings | yes, at least 30 s | yes |
| Discharge overcurrent | 3 | **current build only**: OCD1, OCD2 | - | exact limit, two readings | no | yes |
| Pack overvoltage | 4 | - | yes | yes | yes | yes |
| Pack undervoltage | 5 | - | yes | yes | no | yes |
| Current sensor | 6 | - | - | yes | no | yes |
| Undertemperature | 7 | - | all enabled thermistors | same | yes | yes |
| AFE chip too hot | 8 | OTINT, 85 degC, 2 s | - | - | no | yes |
| Thermistor open or shorted | 9 | - | yes | yes | no | no, shown only |
| Overtemperature | 12 | - | all enabled thermistors | same | yes | yes |
| Open cell wire | 13 | check every 1 s | yes | yes | only if found in Charge | yes |
| **Short circuit in discharge (SCD)** | - | **off** | - | - | - | - |
| Balancing | - | stops over 70 degC die, or after 20 s without a refresh | 10 .. 60 degC, no fault | same | - | - |

The refactoring changed nothing in this table. The overcurrent functions `BmsCore_StepCurrent` and `BmsCore_StepSensor`, and the calibration table, are left out of the voltage build at compile time: without a shunt they never had an input.

### Points for a hardware safety review

1. **Short circuit protection is off** (`AFE_PROT_A_CURRENT` = `0x7C`, bit 7 SCD is 0), as decided for this product. Nothing on this board could interrupt the discharge path. A fuse or an external switch must do it.
2. The voltage build reads no current. **Overcurrent is not detected at all** there.
3. A board that ran the current algorithm and gets the voltage build loses its overcurrent protection. That is the meaning of the voltage build, but the person who flashes it must know.
4. In Discharge no new fault switches DIO23 off, because a flying drone must not lose its supply. A cut that already exists stays.

## Default limits

| Limit | Trip | Clears | Detect | Recovery |
|---|---|---|---|---|
| Cell overvoltage | >= 4400 mV | <= 4350 mV | 6.7 s | 10 s |
| Cell undervoltage | <= 2800 mV | >= 3000 mV | 6.7 s | 10 s |
| Pack overvoltage | 4400 mV x cells | 4350 mV x cells | 6.7 s | 10 s |
| Pack undervoltage | 2800 mV x cells | 3000 mV x cells | 6.7 s | 10 s |
| Overtemperature | >= 60.0 degC | <= 55.0 degC | 10 s | 10 s |
| Undertemperature | <= 0.0 degC | >= 5.0 degC | 10 s | 10 s |
| Charge overcurrent | 35 A | under 31.5 A | AFE 419 ms; MCU two readings, 1 s | 30 s |
| Discharge overcurrent | 110 A, 165 A | under 99 A | AFE 419 ms, 7 ms; MCU 1 s | 10 s |
| Shutdown voltage | off | | 30 s | |

**One default for all chemistries.** These defaults suit LiHV cells (4.35 V full). For LiPo or SSB cells (4.20 V full) 4400 mV is too high: the limits must be set over the app. The chemistry field only chooses the SOC curve and the state detection. It never changes a protection limit. This is the behaviour the firmware had before; please confirm that production sets the limits for 4.2 V packs.

Sources: `BmsThresholds_Defaults()` in [bms_thresholds.c](../../5_Storage/bms_thresholds.c), `BmsConfig_Defaults()` in [bms_config.c](../../5_Storage/bms_config.c).

## Debounce and hysteresis

`BmsCore_StepPackDebounce()` is used for nearly all of them. It is a state with a timer:

```text
           wanted for "detect" long
  OK  ------------------------------->  ACTIVE
   ^                                      |
   +--------------------------------------+
           not wanted for "recovery" long

  not wanted for one single reading: the timer starts again
```

*Hysteresis* means two limits: trip at 4400, clear at 4350. With one limit a cell at 4400 +- 1 mV would switch the charger on and off all the time.

Example, 100 ms per reading, detect 6.7 s: 4401 mV from t = 0. At 6.6 s it is still OK. At 6.7 s it trips. If one reading at 3.0 s shows 4399 mV, the trip comes at 9.8 s.

## From the fault to the pin

```mermaid
flowchart TD
    A[New reading] --> B[Evaluate all protections]
    B --> C{State?}
    C -- Discharge --> D[No new cut]
    C -- Charge --> E[All cut causes count]
    C -- other --> F[All but the open wire]
    D --> G[Keep the existing cuts whose fault is still active]
    E --> G
    F --> G
    G --> H["BmsCore_ApplyCharge(): any cut, or 0x1B 0 from the app? DIO23 Low"]
```

Why the open wire counts only in Charge: a broken sense wire reads as 0 V or as a wrong voltage. The pack may be fine. While charging, the BMS can no longer see that cell and must stop; at rest there is nothing to stop.

## The fault map is frozen

One 32-bit word for the app, the advertising, the fault log and the dashboard: [bms_faults.h](../../2_AFE_Layer/bms_faults.h). Bits never move and are never reused. `_Static_assert` stops the build if a mask changes:

| Mask | Value | Meaning |
|---|---|---|
| `BMS_FAULT_MASK_BMS` | `0x000033FF` | faults of the pack |
| `BMS_FAULT_MASK_LOG` | `0x000031FF` | written to the log: all of them but bit 9 |
| `BMS_FAULT_MASK_CHARGE_CUT` | `0x00003095` | may stop a charge |
| `BMS_FAULT_MASK_PERIPHERAL` | `0x9F000000` | electronics |

Example: `0x00000102` has bits 1 and 8 set (`0x100` = 1 << 8, `0x002` = 1 << 1): cell undervoltage and AFE chip too hot.

Bit 9 (thermistor open or short) is not logged. The requirement "log all faults" and the frozen mask differ here; the mask was left alone.

## Active, latched, edge

- **active**: true now.
- **latched**: was true at least once since the start.
- **edge**: the moment it became true (*risen*) or ended (*cleared*). Only edges go to the log, so a fault that lasts an hour makes one record.

`risen = next & ~previous`: a bit that is 1 now and was 0 before.

## What a fault does to Sleep

Any fault in `BMS_FAULT_MASK_BMS` wakes the board and keeps it awake, so that the buzzer can sound. Undervoltage is the exception: without a shutdown voltage it may sleep, because staying awake would empty the pack further.
