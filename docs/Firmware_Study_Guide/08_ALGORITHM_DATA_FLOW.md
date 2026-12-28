# 8. Algorithms and models

## The pieces

| Piece | File | Origin |
|---|---|---|
| State chart: Standby, Charge, Discharge, Sleep, Configuration | [stt_v002](../../4_Models/generated/stt_v002/asw_batt_stt_machine_V002.c) | MATLAB, with hand edits |
| SOC from the voltage | [soc_v003](../../4_Models/generated/soc_v003/asw_batt_soc_vol_based_est_V003.c) | MATLAB, with hand edits |
| SOC from the current | [soc_current_v001](../../4_Models/generated/soc_current_v001/asw_batt_soc_current_based_est_V001.c) | MATLAB, with hand edits |
| Interface to all of them | [bms_models.c](../../4_Models/bms/bms_models.c) | hand written |
| Wrappers of the chart, the coulomb counter, the LiPo guards | [bms_chart.c](../../4_Models/bms/bms_chart.c), [bms_soc_current.c](../../4_Models/bms/bms_soc_current.c), [bms_lipo.c](../../4_Models/bms/bms_lipo.c) | hand written |
| OCV curves | [bms_ocv.c](../../4_Models/bms/bms_ocv.c) | tables |

### Can the models be generated again?

Not without work. The editable Simulink models exist on the development PC (`ALGO/Voltage_Sense_Algos/V002` and `V003`, `ALGO/Current_Sense_Algos`). But:

- MATLAB is not installed there, so nothing could be generated or compared for this guide;
- the tuning of the last months stands only in the C files, in the blocks `HAND EDITS TO THE GENERATED CODE`. It is **not** in the Simulink models.

**Generating again would lose this tuning.** Whoever does it must first put every point of the `HAND EDITS` blocks into the model, generate, and run `python tools/hosttest/run.py`: the recorded vectors show every difference. No change to the C files in this project has updated a Simulink model.

## Data flow

```mermaid
flowchart TD
    AFE["cells, tick, period, current, link, SW1<br/>BmsCore_OnCellsReady()"] --> RC["Models_ReadCells(): min, max, mean"]
    RC --> RS{Pause or new pack?}
    RS -- yes --> RF[Models_RestartFilters]
    RS -- no --> BM
    RF --> BM{BMS_BUILD_MODE}
    BM -- voltage, LiHV --> CS[Models_CleanScan] --> V3[soc_v003] --> SL[Voltage_SleepSlope] --> CH[state chart]
    BM -- voltage, LiPo --> LP[BmsLipo_Step: filter, guards, chart] --> V3b[soc_v003]
    BM -- current --> CS2[Models_CleanScan] --> CC[soc_current_v001] --> CH2[state chart]
    CH --> P[Models_Publish]
    V3b --> P
    CH2 --> P
    P --> R["reading.model: state, SOC, cycles"] --> OUT[telemetry, advertising, display, fault log, OAD check]
    R --> USE[usage record in flash: SOC, cycles]
```

## Inputs

| Input of the model | Unit | Where it comes from | Converted in |
|---|---|---|---|
| `rtVxx_bsw_batt_voltage` | V, mean cell | `channelMv`, scan filter | `Voltage_StepSoc`, `BmsSocCurrent_Step` |
| `rtVxx_bsw_soc_steps`, `..._step_scale` | 0.1 s | tick difference x 0.1 | same |
| `rtVxx_bsw_batt_current` | A, + charging | `BmsCore_ChargeMa()` x 0.001 | `BmsModels_Step` |
| `..._batt_capacity_...` | Ah | configuration `capacityMah` x 0.001 | `Current_StepSoc` |
| `rtVxx_bsw_min_cell_volt`, `max` | V | `CellScan` / 1000 | `BmsChart_Step` |
| `rtVbx_asw_ble_conn`, `rtVnx_bsw_button_time` | bool, s | core | `BmsChart_Step` |
| `rtVbx_bsw_pas_bal_en` | bool | balancing or a fault keeps the board awake | `BmsChart_SetPassiveBalancing`, `_SetAwake` |

## Chemistry

The configuration field `chemistry` is a text. It is independent of voltage or current build.

| Text | Curve | 100 % at | State detection, voltage build | State detection, current build |
|---|---|---|---|---|
| `LiPo`, `SSB` | 111 points | 4.200 V | LiPo (the released 14S conditions) | current |
| `LiHV` | 111 points | 4.350 V | LiHV (net movement of the voltage) | current |
| `Custom` | 21 points from the app | last point | full at or under 4.250 V: LiPo, else LiHV | current |
| anything else, or `Custom` without a table | LiHV | 4.350 V | LiHV | current |

Nothing detects the chemistry by itself. **To review:** a typing error in the field silently means LiHV. For a 4.2 V pack the SOC would then never reach 100 %. The protection limits do not depend on this field. The behaviour is unchanged.

A change of the curve starts the SOC again from the voltage; the cycle count goes on.

## State detection

Current build, limits in the `HAND EDITS` block:

| Transition | Condition |
|---|---|
| Standby -> Charge | more than +0.2 A for 3.0 s |
| Standby -> Discharge | less than -0.2 A for 1.5 s |
| Charge or Discharge -> Standby | under 0.1 A for 3.0 s |
| Sleep -> Standby | over 0.1 A, SW1, or a phone |
| Standby -> Sleep | 120 s, no phone, no balancing, no fault |

Voltage build, LiHV. The voltage alone cannot tell a load from a cell that settles, so the chart looks at how the slope compares with the slowest one since the last change:

| Transition | Condition |
|---|---|
| Standby -> Charge | rising over 0.15 mV/s for 3 s, on top of the remembered rebound; or a step over 2 mV/s, 60 s after a discharge |
| Standby -> Discharge | falling 0.7 mV/s faster than the settling for 1.5 s (0.35 mV/s if it was quiet before), or 0.15 mV/s for 300 s |
| Charge -> Standby | 12 mV under the peak for 4 s, or under 0.4 mV of rise in 180 s |
| Discharge -> Standby | 8 mV over the lowest voltage and 30 s without a fall, or 60 s without a fall; 180 s if the load was only reduced |

LiPo uses the original MATLAB conditions (0.5 mV/s, 4.19 V) with the guards of `bms_lipo.c`.

## SOC from the voltage

1. Filter, then look the voltage up in the curve.
2. In Discharge add the drop of the load back. It is measured: whatever falls faster than 3 mV in 1 s is the load (at most 150 mV, fading out between 3.45 and 3.30 V).
3. Limit the speed to what a pack can do: Charge 0.06 %/s, Discharge 0.2 %/s, rest 1 % per minute after 10 minutes.
4. Round with a hysteresis of 0.55 %.

Example: cells at 3.70 V under load, 3.78 V before it. The curve would say much less at once; with 80 mV added back it reads 3.78 V, and the display does not jump.

## SOC from the current

```text
change in % = A x (seconds / 3600) / Ah x 100

30 A for 0.1 s with 30 Ah:  30 x 0.1 / 3600 / 30 x 100 = 0.00278 %
```

A float holds about 7 digits. Near 100 % a step of 0.0001 % would be lost. `addexact()` keeps what did not fit and adds it the next time.

Errors add up in every coulomb counter, so it is corrected:

- at most 0.5 A for 30 minutes: go to the value of the curve;
- Charge, at the top of the curve, current under C/20: 100 %;
- Discharge, at the bottom of the curve: towards 0 %.

Currents under 0.1 A are not counted: that is the offset of the sensor.

## Cycles

One cycle is 100 % out and 100 % in.

- Voltage build: 0.25 per SOC percent of change; 200 changes x 0.25 = 50 = one cycle.
- Current build: Ah in + Ah out; twice the capacity = one cycle (60 Ah for 30 Ah).

The progress is stored as 0 .. 19999, in steps of 0.01 % of SOC, so it survives a power loss.

## Pauses

| Pause | What happens |
|---|---|
| up to 1 s | nothing |
| longer | filters start again, SOC stays, 2 s warm-up |
| up to 2 min, current build | the mean of the current before and after is counted for the time |
| over 30 min, voltage build | the SOC starts again from the voltage |
| power loss | the SOC shown before is used, if it is within 15 % of the new one |
