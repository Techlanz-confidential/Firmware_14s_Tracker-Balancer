# Current Calibration Guide

How to calibrate the measured current (`CC3`) with the dashboard, or over BLE.

> **Sample while the current flows, save in Standby.**

## In short

1. Let a steady current flow.
2. Press **Sample** in the row nearest to it, and read the clamp meter during the same 4 seconds.
3. Type the clamp meter value next to it, without a sign.
4. Repeat at another current. One point works; a low and a high one, charging and discharging, is best.
5. Stop the current, wait for **Standby**, press **Apply and save**, hold **SW1** for 3 s.

**What is written:** the AFE's **CC Gain** (`0x91A8`), and Capacity Gain (`0x91AC`), which belongs to it. The AFE multiplies the voltage across the shunt by CC Gain to get amps, `CC Gain = 7.4768 / shunt in mΩ`. So the board finds the shunt value that fits your points, stores it, and writes the gain from it at every start. What is then still off at a point, the firmware corrects.

Example: the BMS shows 29.1 A, the meter 30.0 A. The shunt goes from 110.0 to 106.7 µΩ and CC Gain from 67.97 to 70.07: the BMS then shows 30.0 A.

## 1. Before you start

- The board must be in current mode: **Configuration → Build mode = 2**, **Stage field**, **Submit changes**, confirm with **SW1**. In voltage mode the current always reads 0 and the calibration page is locked.
- A DC clamp meter on the main pack cable, and a charger and/or load that holds a steady current.

## 2. What the board stores

1. **One shunt value** (field `18`, 0.1 µΩ, default 110 µΩ). It sets the AFE current gain (CC Gain), and scales the AFE's own overcurrent limits.
2. **A point table**: what is still wrong at each calibrated current after that. This is what corrects a zero offset, a difference between charge and discharge, or a bend in the curve. Between points the correction is linear, and 0 A always stays 0 A.

Both survive a power cycle. The board does the calculation, so any BLE client can use it (command `0x23`).

## 3. With the dashboard

1. Open **Current Calibration**.
2. Start a steady current. Press **Sample** on the row nearest to it, on the charging or discharging side. The BMS column fills in after 4 s. It is refused if the current is under 1 A, not steady, or flowing the other way.
3. Type the clamp meter reading in the same row, as a positive number.
4. Repeat at other currents. One point works. For the best result take at least a low and a high one in both directions.
5. **Preview** shows the charge and discharge factors. If they differ, the point table is doing real work.
6. Stop the current, wait for **Standby**, press **Apply and save**, and confirm with **SW1** within 12 s.
7. Apply a known current again and compare. Do a power cycle and check that **Point table in use** is still shown.

**If you know the shunt value:** type it in the **Shunt** box with no points entered. This ends a saved point table.

**Remove saved points** goes back to the shunt value alone.

## 4. Over BLE

See `BLE_APP_COMMANDS.md`: Section 5.10b for `0x23` (up to 10 points), and the one-point flow with fields `19`/`20` in Section 5.7. The one-point flow replaces a saved point table.

## 5. Messages

| Message | Meaning |
|---|---|
| The board is in voltage mode | Set Build mode to 2 first |
| The point at … A does not fit the others | It is more than 10 % (and 0.5 A) away from the fit, or a current was entered twice. Take it again |
| Use either the points or a new shunt value, not both | The points were measured with the stored shunt. Restore it, or clear the points |
| refused: only allowed while the BMS is in Standby | Stop the load or charger and wait |
| expired | SW1 was not confirmed within 12 s. Press **Apply and save** again |

## 6. Locking calibration

`BMS_CFG_SHUNT_CAL_ENABLE` `0` in `5_Storage/bms_config.h` makes calibration read-only. What is stored stays in use.

## 7. Pack voltage

PACK gain calibration (`0x22`) is switched off in this firmware (`BMS_PACK_GAIN_CAL_ENABLED` `0` in `6_SOC_Indicator/bms_features.h`).
