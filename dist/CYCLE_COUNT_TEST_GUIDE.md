# Cycle count test guide (power-supply ramps)

For the tester running cycle-count tests at different ramp rates. It explains how the board counts cycles, what to expect at each ramp rate, and how to record a run with the dashboard.

Board firmware must be **0.6.7 or later**. Check *Faults and recovery → Board configuration → Firmware* in the dashboard.

**Running the dashboard.** It is one file, `VouwlBatt_Dashboard_<version>.py`. You need Windows 10/11 with Bluetooth LE switched on, and Python 3.10+ from python.org (3.11 or 3.12 recommended; tick "Add python.exe to PATH"). Install the Bluetooth library once:

```
python -m pip install bleak==3.0.0
```

Then start the dashboard:

```
python VouwlBatt_Dashboard_0.6.7.py
```

Add `--check` to test the setup without opening the window. It should print `Dashboard ready: ...`.

## 1. Where the count comes from

```
14 cells read by the AFE every 100 ms
  → mean cell voltage (all 14 mapped cells)
  → median of the last 3 readings (removes a single spike)
  → MATLAB V003 SOC model, one step every 100 ms
       → SOC %  (MATLAB OCV table, rounded UP to a whole percent)
            ├─ MATLAB cycle count     (inside the V003 model)
            └─ Firmware partial cycles (firmware, beside the model)
```

Everything works from the **mean cell voltage**. With a supply or cell simulator, the per-cell voltage is the pack voltage ÷ 14.

Both counters run in **every battery state: Standby, Charge, Discharge, Sleep**. The charge/discharge state machine (V002) does not feed either counter, so the state shown in the GUI does not matter for counting.

Both counters are kept in RAM only. **A board reset or power loss restarts them**: the MATLAB count goes back to 1 and partial cycles go back to 0. If *MCU uptime* drops back to near zero during a run, the board reset.

## 2. SOC from voltage (MATLAB OCV table)

SOC comes from the 111-point table in `asw_batt_soc_vol_based_est_V003_data.c`, interpolated between points and then rounded up to a whole percent:

| Cell V | 2.80 | 2.90 | 3.00 | 3.10 | 3.20 | 3.30 | 3.40 | 3.50 | 3.60 | 3.70 | 3.80 | 3.90 | 4.00 | 4.10 | 4.20 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| SOC % | 1 | 2 | 3 | 5 | 8 | 11 | 18 | 28 | 43 | 55 | 66 | 77 | 86 | 99 | 100 |

Voltage needed to move SOC by 1 %:

| Cell V range | mV per 1 % SOC |
|---|---|
| 2.82 – 3.00 | ≈ 79 |
| 3.00 – 3.30 | ≈ 37 |
| 3.30 – 3.50 | ≈ 12 |
| 3.50 – 3.70 | ≈ 7.3 |
| 3.70 – 3.90 | ≈ 9.5 |
| 3.90 – 4.00 | ≈ 10.4 |
| 4.00 – 4.10 | ≈ 7.9 |
| 4.10 – 4.20 | ≈ 64 |
| steepest single table segment | 5.4 |

Below 2.8156 V SOC stays at 1 %. At 4.20 V and above it is 100 %.

### How the SOC model follows the voltage

The model has two modes, shown as *Estimator* in the GUI (2 = rest, 3 = active):

* **Active (3).** Entered as soon as the voltage changes by **1.2 mV/s or more**, which every ramp does. SOC is then recomputed **once per second** from the voltage at that second. The model stays active until the voltage has been flat for **30 minutes in total**.
* **Rest (2).** SOC is recomputed every 100 ms straight from the voltage.

So during and shortly after a ramp, **SOC can change at most once per second**.

## 3. Counter 1: MATLAB cycle count (V003 model)

Shown in the GUI as **MATLAB cycle count · capacity sum x / 50**.

* It starts at **1** when the board boots.
* Every time the whole-number SOC % changes, up or down and by **any amount**, the capacity sum goes up by **0.25**.
* When the capacity sum reaches **50** (2 × 25), the cycle count goes up by 1 on the next step where SOC does not change. The next SOC change restarts the sum at 0.25.
* So **one MATLAB cycle = 200 SOC changes**. A full sweep from 1 % to 100 % and back to 1 % is 198 changes, so it is about one cycle. The count ticks over two changes into the next sweep.

**Important for ramp-rate tests:** a jump of several percent at once still counts as **one** change (0.25). Because SOC updates once per second during a ramp, the MATLAB count is exact only while SOC moves **at most 1 % per second**:

Simulated with the real model code (the same C that runs on the board, 100 ms steps). Each row is one sweep 3.00 → 4.10 → 3.00 V/cell, which is 192 SOC changes:

| Per-cell ramp | 14S pack ramp | MATLAB changes counted | Firmware SOC moved | MATLAB / firmware |
|---|---|---|---|---|
| 0.5 mV/s | 0.42 V/min | 192 | 192 | 1.00 |
| 1 mV/s | 0.84 V/min | 194 | 194 | 1.00 (2 boundary flickers, see section 5) |
| 2 – 6 mV/s | 1.7 – 5.0 V/min | 192 | 192 | 1.00 |
| 8 mV/s | 6.7 V/min | 182 | 192 | 0.95 |
| 10 mV/s | 8.4 V/min | 167 | 192 | 0.87 |
| 15 mV/s | 12.6 V/min | 122 | 192 | 0.64 |
| 30 mV/s | 25.2 V/min | 69 | 192 | 0.36 |

So the MATLAB count is exact up to about **6 mV/s per cell (5 V/min on a 14S pack)** and misses more and more above that. The firmware partial counter is exact at every rate.

## 4. Counter 2: firmware partial cycles

Shown in the GUI as **Partial cycles x.xx · SOC +a% / −b% since boot**.

* Every rise in SOC adds **the full size of the rise** to *a*; a jump of 3 % adds 3.
* Every fall adds its full size to *b*.
* **Partial cycles = a ÷ 100**. Only rises count toward it, so one full charge from 0 to 100 % is 1.00 partial cycles.
* It starts counting once the model has had 20 valid steps (about 2 s after boot or after a gap in readings).
* Because it adds the full size of every jump, ramp rate does not change it. Use it as the reference when checking the MATLAB count at fast ramps.

## 5. Things that can surprise you

* **Holding the voltage right on a SOC boundary.** If the cell voltage sits exactly where SOC goes from, say, 55 % to 56 %, small noise can make SOC flicker between the two. Each flicker counts as a change for MATLAB (+0.25) and as +1 % / −1 % for the partial counter. When holding a voltage, park it mid-way between two table points, not on a boundary.
* **Stepped ramps.** Many supplies "ramp" in steps, for example +10 mV every few seconds. Each step is a short fast change, so judge the ramp rate by the step size and how often SOC moves, not only by the average V/min.
* **Above 4.20 V or below 2.82 V,** SOC is pinned at 100 % or 1 %, so nothing counts there.
* **The charge/discharge state** (Standby, Charge, Discharge) does not affect either counter. Ramps above about 0.5 mV/s per cell usually show *Charge* while rising, and that is expected.

## 6. Checking a run

For a ramp from cell voltage V1 to V2 (SOC from the table above):

* **SOC changes expected:** |SOC%(V2) − SOC%(V1)|
* **MATLAB capacity sum expected to rise by:** 0.25 × that number, if the ramp is under the limit in section 3. Add 1 to the cycle count every 200 changes.
* **Partial counter:** *a* rises by the SOC gained on rising ramps, and *b* by the SOC lost on falling ramps.

You can also count from the CSV which changes MATLAB registered:
`MATLAB changes = 200 × (cycle count − start cycle count) + 4 × (capacity sum − start capacity sum)`
and compare it with `(soc_gained_pct + soc_lost_pct) − start values`. A ratio below 1 means the ramp was too fast for the MATLAB count (section 3).

Example test plan per ramp rate (14S, from rest at 3.00 V/cell = 42.0 V pack):

1. Ramp up to 4.10 V/cell (57.4 V), hold 2 min.
2. Ramp down to 3.00 V/cell (42.0 V), hold 2 min.
3. Repeat. Each up+down pair is 3 → 99 → 3 % = 192 SOC changes, which is 48 on the capacity sum. Expect the MATLAB cycle count to go up by 1 during the second pair (after 200 changes), and partial cycles to go up by 0.96 per pair.
4. Repeat the plan at each ramp rate and compare with the table in section 3.

## 7. Recording with the dashboard

1. Start the dashboard (`python VouwlBatt_Dashboard_0.6.7.py`), click **Scan**, pick the board, then **Connect**. The board accepts one connection at a time, so close any other app connected to it.
2. On **Live telemetry**, click **Start CSV** and choose a file name, for example `ramp_5mVs_run1.csv`.
3. Run the ramp. The GUI updates the cell voltages every 2 s. SOC, MATLAB cycle count and partial cycles update about every 8–9 s.
4. Click **Stop CSV** when done. Keep the dashboard connected for the whole run.

The CSV has one row per BLE packet, and each row holds the latest value of every field. The columns for this test are:

| Column | Meaning |
|---|---|
| `received_utc` | PC time of the packet |
| `mean_cell_v` | mean cell voltage fed to the model (V) |
| `soc_input_v` | after the 3-sample median (what V003 sees) |
| `soc`, `estimator` | SOC % and estimator mode (2 rest, 3 active) |
| `matlab_cycle_count`, `matlab_capacity_sum` | Counter 1 |
| `partial_cycles`, `soc_gained_pct`, `soc_lost_pct` | Counter 2 |
| `chart_label` | Standby / Charge / Discharge (for information only) |
| `model_interval_ms` | time between model steps; should be 100 |
| `uptime_ms` | MCU uptime; a drop means the board reset |
| `frame_type` | `0xB1` rows are where the cycle columns were refreshed |

Ramp rate from the CSV = change in `mean_cell_v` ÷ change in time, using `received_utc`.

## 8. Charge cut-off button (not needed for supply ramps)

The Live telemetry tab also has **Cut off charging (DIO23 High)** and **Allow charging (DIO23 Low)**. The board boots with charging allowed, and a reset always returns it to allowed. These buttons do not affect the counters.
