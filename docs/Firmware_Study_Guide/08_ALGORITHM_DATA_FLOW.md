# 8. Algorithms and models

## The pieces

| Piece | File | Origin |
|---|---|---|
| State chart: Standby, Charge, Discharge, Sleep, Configuration | [stt_v002](../../4_Models/generated/stt_v002/asw_batt_stt_machine_V002.c) | MATLAB, with hand edits |
| SOC from the voltage | [soc_v003](../../4_Models/generated/soc_v003/asw_batt_soc_vol_based_est_V003.c) | MATLAB, with hand edits |
| SOC from the current | [soc_current_v001](../../4_Models/generated/soc_current_v001/asw_batt_soc_current_based_est_V001.c) | MATLAB, with hand edits |
| Interface to all of them | [bms_models.c](../../4_Models/bms/bms_models.c) | hand written |
| OCV curves | [V003 shared OCV](../../4_Models/generated/soc_v003/asw_batt_soc_vol_based_est_V003.c) | tables |

### Can the models be generated again?

Not without work. The editable Simulink models exist on the development PC (`ALGO/Voltage_Sense_Algos/V002` and `V003`, `ALGO/Current_Sense_Algos`). But:

- MATLAB is not installed there, so nothing could be generated or compared for this guide;
- the tuning of the last months stands only in the C files, in the blocks `HAND EDITS TO THE GENERATED CODE`. It is **not** in the Simulink models.

**Generating again would lose this tuning.** Whoever does it must first put every point of the `HAND EDITS` blocks into the model, generate, and run `python tools/hosttest/run.py`: the recorded vectors show every difference. No change to the C files in this project has updated a Simulink model.

## Follow one sample in the debugger

Start in **BmsCore_OnCellsReady**, then step into **Battery_Process**. To see the slow services in execution order, open **App_RunScheduledTasks**.

| Breakpoint | What to watch |
|---|---|
| [app_main.c line 329](../../1_Init/app_main.c#L329) | Direct calls in the BLE task. Each if checks its own period. |
| [bq76952_sm.c line 2973](../../2_AFE_Layer/bq76952_sm.c#L2973) | Sixteen signed millivolt readings before software trims. |
| [bms_core.c line 2614](../../2_AFE_Layer/bms_core.c#L2614) | The cell array after trims and conditional skew correction, the bit mask and the last available CC3 current. |
| [bms_models.c line 438](../../4_Models/bms/bms_models.c#L438) | Compare scan.meanV before the filter with filteredMean_V after it. |
| [asw_batt_soc_vol_based_est_V003.c line 924](../../4_Models/generated/soc_v003/asw_batt_soc_vol_based_est_V003.c#L924) | Voltage build. Read the actual mean cell voltage supplied to V003. |
| [asw_batt_soc_current_based_est_V001.c line 719](../../4_Models/generated/soc_current_v001/asw_batt_soc_current_based_est_V001.c#L719) | Current build. Watch drop_V, the corrected voltage and the amperes assigned on the next line. |
| [asw_batt_stt_machine_V002.c line 1039](../../4_Models/generated/stt_v002/asw_batt_stt_machine_V002.c#L1039) | Accepted cell extremes in volts, measured current, button and link state at V002. |
| [bms_telemetry.c line 577](../../3_BLE/bms_telemetry.c#L577) | Compare reading->channelMv with displayFilter.outputMv before packing the BLE frame. |

Optimized builds may inline functions or remove local variables. Use the host tests named ports in models.test and models_current.test to inspect a repeatable example.

## Data flow

```mermaid
flowchart TD
    AFE[BmsCore_OnCellsReady] --> IN[BatteryInput]
    IN --> RUN[Battery_Process]
    RUN --> RC[ReadConnectedCells]
    RC --> CHECK{Valid?}
    CHECK -- no --> STOP[Keep previous outputs and update validity]
    CHECK -- yes --> FILTER[FilterCellMean when awake or use mean in Sleep]
    FILTER --> BUILD{Build and chemistry}
    BUILD -- LiPo voltage --> LP[BatteryState_LiPoStep] --> VS[VoltageSoc_Step]
    VS --> DONE[BatteryState_LiPoAfterSoc]
    BUILD -- LiHV voltage --> HV[VoltageSoc_Step] --> WAKE[VoltageSoc_SleepSlope] --> CH[BatteryState_Step]
    BUILD -- current --> CC[CurrentSoc_Step] --> CH
    CH --> P[PublishResult]
    DONE --> P
    P --> OUT[afe_work.model then core_snapshot.model]
    OUT --> BLE[BLE 0xA9 and display]
```

## Inputs

In BmsCore_OnCellsReady, input.channel_mV borrows the address of sample->channelMv. No array is copied. The mask selects physical channels. For example, 0xC3FF selects VC1 through VC10, then VC15 and VC16. The input object exists until the callback returns. Battery_Process reads it through a const pointer and writes the result through &sample->model. Both pointers are required. The function returns void.

**Worked example from the tests.** Channels 1 and 3 read 3780 and 3820 mV, with the unused channel 2 deliberately set to 6000 mV. Mask 0x0005 ignores channel 2. On a fresh scan the mean is 7600 / (2 x 1000) = 3.800 V. The state chart receives 3.780 V and 3.820 V.

- Voltage mode supplies 3.800 V to V003. The current input to the chart is zero.
- With +2000 mA and 5 milliohms per cell, V001 receives 3.800 - 2 x 0.005 = 3.790 V and +2 A.
- After a two-second gap ending at -4 A, V001 receives 3.820 V and integrates the average of +2 A and -4 A, or -1 A. The state chart receives -4 A.
- The pack voltage and the BLE display median never feed either estimator.

**Where to tune.** V002 holds LIPO_*, STT_* and the state guards. V003 holds the shared LiPo, LiHV and custom OCV tables, their endpoints, the 4250 mV profile boundary and voltage estimator settings. V001 holds current deadband, rest, taper and gap settings. These macros preserve existing values. There is no automatic chemistry inference from the instantaneous cell voltage. Protection settings remain separate.


| Input of the model | Unit | Where it comes from | Converted in |
|---|---|---|---|
| `rtVxx_bsw_batt_voltage` | V, mean cell | `channelMv`, scan filter | `VoltageSoc_Step`, `CurrentSoc_Step` |
| `rtVxx_bsw_soc_steps`, `..._step_scale` | 0.1 s | tick difference x 0.1 | same |
| `rtVxx_bsw_batt_current` | A, + charging | `BmsCore_ChargeMa()` x 0.001 | `Battery_Process` |
| `..._batt_capacity_...` | Ah | configuration `capacityMah` x 0.001 | `CurrentSoc_Step` |
| `rtVxx_bsw_min_cell_volt`, `max` | V | `CellScan` / 1000 | `BatteryState_Step` |
| `rtVbx_asw_ble_conn`, `rtVnx_bsw_button_time` | bool, s | core | `BatteryState_Step` |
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
| Charge or Discharge -> Standby | charge below +0.1 A or discharge above -0.1 A for 30 steps |
| Sleep -> Standby | over 0.1 A, SW1, or a phone |
| Standby -> Sleep | 120 s, no phone, no balancing, no fault |

Voltage build, LiHV. The voltage alone cannot tell a load from a cell that settles, so the chart looks at how the slope compares with the slowest one since the last change:

| Transition | Condition |
|---|---|
| Standby -> Charge | rising over 0.15 mV/s for 3 s, on top of the remembered rebound; or a step over 2 mV/s, 60 s after a discharge |
| Standby -> Discharge | falling 0.7 mV/s faster than the settling for 1.5 s (0.35 mV/s if it was quiet before), or 0.15 mV/s for 300 s |
| Charge -> Standby | 12 mV under the peak for 4 s, or under 0.4 mV of rise in 180 s |
| Discharge -> Standby | 8 mV over the lowest voltage and 30 s without a fall, or 60 s without a fall; 180 s if the load was only reduced |

LiPo uses the original MATLAB conditions (0.5 mV/s, 4.19 V) with the guards in V002. Nominal LiPo flat exit counts are 100 steps below or at 4.19 V and 250 above. The charge guard can extend the time before those counts start.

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

Current magnitudes at or below 0.1 A are not counted: that is the offset of the sensor.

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
