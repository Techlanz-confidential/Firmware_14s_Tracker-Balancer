# Current Calibration Guide (`temp_VWL_Vtg_1`)

This guide explains how to calibrate the BMS current measurement (`CC3`) using the Python Dashboard GUI or raw BLE commands on **`temp_VWL_Vtg_1`**.

> **Golden Rule — Sample Under Current, Save Only in Standby:**
> You **keep charging/discharging running** while clicking **Sample BMS** and reading the clamp meter. You **must stop charging/discharging** and wait for **Standby (`batteryState = 0`)** before clicking **Apply & Save to NVM** (or sending `0x19` / `0x1A 01`).

---

## 1. Prerequisites & Equipment

- BMS board flashed with **`temp_VWL_Vtg_1`** (`ENABLE_CURRENT_CALIBRATION = 1`, `ENABLE_GUI_TEST_CONTROLS = 1`)
- Calibrated DC **clamp meter** placed around the main pack power cable (`B+` or `B-`/`P-`)
- Regulated charger and/or DC load capable of steady steps (e.g., `10 A`, `20 A`, `30 A`, `40 A`, `50 A`)
- Python Dashboard launched from `tools/`:
  ```bash
  cd tools
  python -m bms_dashboard
  ```

---

## 2. How Firmware Current Calibration Works

The firmware computes the BQ76952 `CC Gain` and `Capacity Gain` from one persistent calibration parameter stored in dual-slot NVM: `shuntUohmX10` (units of `0.1 µΩ`; default `1100` = `110.0 µΩ`, valid range `100..10000` = `10.0..1000.0 µΩ`).

- **At boot:** `BmsConfig_Load()` loads saved NVM `shuntUohmX10`, and `BmsTelemetry_Start()` pushes it into the AFE driver (`BmsAfe_SetShunt()`) before initial AFE configuration runs.
- **After saving:** Confirming a calibration save writes `shuntUohmX10`, `currentCalClampMa`, and `currentCalAfeMa` into NVM and immediately re-programs `CC Gain` on the BQ76952.
- **Persistence:** Once saved, the calibrated shunt survives power cycles and firmware resets—even after `ENABLE_CURRENT_CALIBRATION` is later switched to `0` for production.

---

## 3. Method 1 — Python Dashboard GUI (`Current Calibration` Tab)

### Step 1: Connect & Read Existing Shunt
1. On the **Live telemetry** tab, select your BMS device (`Vouwl...`, IBIS) and click **Connect**.
2. Wait ~2 s for **Configuration** to finish reading automatically (the **Stored NVM shunt** label on the **Current Calibration** tab will update from `—` to e.g. `110.0 µΩ`).
3. Open the **Current Calibration** tab.

### Step 2: Sample Charging & Discharging Test Points (While Current Flows)
You can calibrate with **1 point** or up to **10 points** (`10, 20, 30, 40, 50 A` charging and `10, 20, 30, 40, 50 A` discharging). Unused rows with blank Clamp boxes are skipped.

For each test point you choose to measure:
1. Start a steady current (charging or discharging) at that test level.
2. Wait ~2 s for the clamp meter and live **Live BMS CC3** readout to settle.
3. Click **Sample BMS** on the matching row.
   - The GUI takes **8 consecutive `CC3` samples** (~2.4 s) and fills that row's **BMS (A)** field with the averaged magnitude.
   - *Note:* **Sample BMS** only reads telemetry notifications (`0xA7`/`0xB3`/`0xB4`); it never sends BLE writes.
4. Read your external clamp meter at that same current and enter the positive current magnitude (in Amps, e.g. `40.6`) into that row's **Clamp meter (A)** field.
5. *(Optional)* Repeat at additional charge/discharge currents for a multi-point fit.

> **Direct Shunt Override:** If you already know the exact effective shunt resistance (e.g., `67.2 µΩ`), type it directly into **Shunt resistance (µΩ)** (`10.0..1000.0`) and leave all **Clamp meter (A)** boxes blank.

### Step 3: Preview Calculation
Click **Preview calibration**. The GUI checks every entered point and computes:
- Independent **Charge factor** and **Discharge factor** (diagnostics)
- **Combined ratio** via zero-intercept least-squares:
  $$\text{Combined ratio} = \frac{\sum |I_{\text{bms}}| \cdot |I_{\text{clamp}}|}{\sum |I_{\text{clamp}}|^2}$$
- **Effective shunt:**
  $$\text{shunt}_{\text{new}} = \text{round}\!\left(\text{shunt}_{\text{base}} \times \text{Combined ratio}\right)$$

*(Validation rejects any point with current `<= 0 A`, ratio outside `0.25 .. 4.0`, or resulting shunt outside `10.0 .. 1000.0 µΩ`.)*

### Step 4: Stop Current, Return to Standby & Save to NVM
1. **Disconnect/stop** the charger and load completely.
2. Switch briefly to **Live telemetry** (or check status) and confirm **Battery state** shows **`Standby (0)`** (not `Charge`, `Discharge`, or `Storage`).
   - *Note:* On voltage-based state detection (`temp_VWL_Vtg_1`), after stopping charge/discharge, wait a few seconds until the voltage-slope settle guard returns to `Standby (0)`.
3. Return to **Current Calibration** and click **Apply & Save to NVM**.
   - The GUI stages fields `18` (`shuntUohmX10`), `19` (`currentCalClampMa`), and `20` (`currentCalAfeMa`) and submits (`0x1A 01`).
4. When prompted (`Submitted! Click 'SW1 (Confirm Config)' now to save to NVM (12 s left)`):
   - Click the **`SW1 (Confirm Config)`** button in the bottom bar within **12 s** (sends `1E 01 00 00`), **or** hold the physical **`SW1`** button for **3 s**.
5. Wait until status says **`Calibration result: confirmed and stored.`**
   - **Stored NVM shunt** refreshes automatically from the live board record, and the **Live telemetry** tab (`CC3` current and `0xB4` active shunt) reflects the calibrated current immediately.

### Step 5: Verify Calibration
Re-apply a known test current (for example `20 A` or `40 A`) and confirm **Live BMS CC3** now matches the external clamp meter reading. Power-cycle the BMS and reconnect to verify **Stored NVM shunt** persists across reboot.

---

## 4. Method 2 — Mobile / Flutter App Over BLE (`0xFFF3`)

Preconditions: Pack is in **Standby (`0xA9[4] == 0`, not Storage)** and `0x18 FF 00 00` ACK `[18] == 1` (`shuntCalWritable == 1`).

1. **Stage calibration parameters (`0x19`):**
   - **Option A — Firmware calculates shunt (1-point or averaged pair):**
     Average `0xA7[14..15]` (`10 mA` units -> magnitude in mA `bmsMa`) and read clamp meter (`meterMa`, check `0.25 < bmsMa / meterMa < 4`):
     - Field `19` (`currentCalClampMa`, `int32` LE): `19 13 00 04 <meterMa 4B>`
     - Field `20` (`currentCalAfeMa`, `int32` LE): `19 14 00 04 <bmsMa 4B>`
     - Submit (`1A 01 00 00`): firmware computes `shuntUohmX10 = liveShunt * bmsMa / meterMa`.
   - **Option B — App writes pre-computed shunt directly:**
     - Field `18` (`shuntUohmX10`, `uint16` LE, `100..10000`, `1100 = 110.0 µΩ`): `19 12 00 02 <shuntX10 2B>`
     - *(Optionally also write fields `19`/`20` to log the last clamp/BMS currents; whenever field `18` changes from live `shuntUohmX10`, field `18` takes precedence.)*
2. **Submit:** Write `1A 01 00 00` -> expect ACK `0xA6` with `result = 0`.
3. **Confirm (within 12 s):** Send `1E 01 00 00` (temp test build) or hold physical `SW1` for `3 s`.
4. **Poll & Verify:** Poll `18 FF 00 00` every `~400 ms` until `ACK[4] == 0`; verify `ACK[5] == 1` (`confirmed and stored`), then re-read `18 00 00 00` and confirm `shuntUohmX10` updated.

---

## 5. Production Lockout After Calibration (`ENABLE_CURRENT_CALIBRATION = 0`)

When calibration is complete and you prepare production firmware:
1. Set `ENABLE_CURRENT_CALIBRATION` to `0` in `6_SOC_Indicator/bms_features.h` (and `False` in `tools/bms_dashboard/features.py`).
2. Rebuild and flash.
3. The **Current Calibration** GUI tab and BLE calibration writes (`19 12..14`) are disabled (`ACK = 6`), **while any previously calibrated `shuntUohmX10` stored in NVM stays untouched and continues scaling current measurements normally.**

---

## Pack Voltage Calibration (same dashboard tab, section 4)

> **Switched off in the current firmware** (`BMS_PACK_GAIN_CAL_ENABLED` `0` in `6_SOC_Indicator/bms_features.h`): `0x22` answers `ACK = 5`, the AFE keeps its factory trim, and the dashboard hides the section.

1. In Standby, with no charger or load, measure the pack terminals with a trusted meter.
2. Enter the reading in volts and click **Calibrate & Save**. The board averages the raw PACK pin counts for about 2 s.
3. Confirm with **SW1** within 12 s. The new gain goes to the AFE register `Pack Gain` (`0x91A0`), is read back, and is written again after every AFE reset.
4. Compare **Pack voltage** in Live telemetry with the meter. **Back to factory trim** undoes the calibration.

---

## 6. Troubleshooting

| Symptom / Message | Cause | Fix |
|---|---|---|
| `Apply & Save to NVM` / **SW1** button greyed out | Firmware built with `ENABLE_CURRENT_CALIBRATION = 0` or not connected | Check `0x18` ACK `[18] == 1` and `0xAD[19] & 0x04` on `temp_VWL_Vtg_1` |
| `refused: only allowed while the BMS is in Standby` (`ACK = 7`) | Pack is in `Charge`, `Discharge`, `Storage`, or `Sleep` | Stop load/charger and wait until **Live telemetry** shows `Standby (0)` |
| `expired (no Configuration confirmation)` (`result = 2`) | Did not confirm within `12 s` after clicking **Apply & Save to NVM** | Retry **Apply & Save to NVM** and click **`SW1 (Confirm Config)`** promptly |
| Ratio outside `0.25 .. 4.0` | Clamp meter entered in wrong unit (mA vs A) or wrong row reading | Enter **Clamp meter** in whole/decimal **Amps** (`>= 0.1 A`), magnitude only |
| Shunt outside `10.0 .. 1000.0 µΩ` | Calculated shunt below `10 µΩ` or above `1000 µΩ` | Check base shunt and clamp vs BMS readings |
