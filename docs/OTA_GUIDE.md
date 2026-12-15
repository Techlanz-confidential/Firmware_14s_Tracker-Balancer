# BMS Over-the-Air (OTA / OAD) Firmware Update Guide

This guide explains how to update the **IBIS / Tracker BMS (CC2340R53)** over BLE using `oad_updater.py`.  
It applies to **Voltage Build** (`VWL_Vtg_1` / `temp_VWL_Vtg_1`) and **Current Build** (`VWL_Curr_1`).

---

## 1. Prerequisites

### Software Setup
Install the required Python packages once:
```bash
pip install bleak cryptography
```
Run the updater from the repository root (`basic_ble`):
```bash
python oad_updater.py
```

### Board & Pack Conditions
1. **Bootloader + A/B App Already Flashed Once:**  
   The BMS must already have MCUboot (`0x00000`) and a Dual-Image OAD application (`0x06000`) programmed via UniFlash/CCS (`Release/basic_ble.hex` or `Release/basic_ble_v1.bin`).
2. **Disconnect Other BLE Clients:**  
   Close `bms_dashboard`, phone apps, or BLE scanners before starting `oad_updater.py`. The board must be advertising.
3. **Production Safety Gate (`OAD_ENFORCE_BMS_SAFETY_GATE = 1`):**  
   When connected to a battery pack, the firmware accepts OTA only if **all** of these hold:
   - Pack state is **Standby (`0`)**, **Sleep (`11`)**, or **Storage (`12`)** *(not Charging or Discharging)*.
   - **SOC ≥ 30%**.
   - **Zero active or latched AFE/safety faults**.
4. **Version Gate (`OAD_ENFORCE_VERSION_GATE = 1`):**  
   The candidate `.bin` image header version **must be strictly higher** than the currently running image (e.g., running `0.6.32` accepts `0.6.33`). Same-version and downgrades are refused.

---

## 2. Which Binary to Upload

After a clean **Release** build in CCS, `Release/` contains:
- `basic_ble_v1.bin` — Signed with primary version (e.g. `0.6.32`) for **initial wire flashing at `0x6000`**.
- `basic_ble_v2.bin` — Signed with bumped version (e.g. `0.6.33`) for **BLE OTA upload** via `oad_updater.py`.

> **Tip:** Make sure you build the branch you actually intend to deploy (`VWL_Vtg_1`, `VWL_Curr_1`, or `temp_VWL_Vtg_1`) before uploading `Release/basic_ble_v2.bin`.

---

## 3. Step-by-Step OTA Procedure

1. **Launch `oad_updater.py`:**
   ```bash
   python oad_updater.py
   ```
2. **Enter Device MAC Address:**  
   Type the BMS Bluetooth MAC address in the **Device → MAC Address** box (from `bms_dashboard` or a BLE scan). *(The tool also falls back to scanning names containing `VOUWL`, `BMS`, or `OAD` if needed.)*
3. **Select the Signed Firmware `.bin`:**
   - Click **Browse** in **Firmware Image** (defaults to `Release/`).
   - Select `Release/basic_ble_v2.bin` (or your newer signed `.bin`).
   - Confirm the info line shows **`Magic: OK`**, the expected **`Version`**, and **`✔ Signed`**.
   - Leave **OAD Version (`Major.Minor.Rev`)** as auto-filled from the file header so the pre-signed signature stays intact.
4. **Start the Transfer:**
   - Click **Start OAD Update** and confirm the dialog.
   - **Do NOT power off or disconnect the battery** while uploading.
5. **Reboot & Automatic Swap Verification:**
   - Once blocks reach `100%`, the tool sends `Enable Image (0x04)`.
   - The BMS resets, MCUboot verifies the ECDSA-P256 / SHA-256 signature and swaps the new image into primary flash (~5–15 s).
   - After boot, leave power connected for at least **5–10 seconds** so the firmware marks the new image confirmed (`image_ok`) and does not revert on the next reset.

> **Note on Key Rotation card:** Only use the **Key Rotation** panel if your deployment uses signed L1/L2 AWS key rotation packets. Leave it unused for standard SDK-signed builds.

---

## 4. Releasing a Newer Version (Subsequent OTAs)

If your board is already running `0.6.33` and you need to push a newer OTA:
- **Recommended (CCS Release build):** Update `BMS_FW_VERSION_*` in `1_Init/bms_version.h` and `ble.mcubootSignVersion1` / `ble.mcubootSignVersion2` in `basic_ble.syscfg` (e.g. `0.6.34` / `0.6.35`), run a clean Release build, and flash `Release/basic_ble_v2.bin`.
- **Note on NV data:** Config, thresholds, usage hours/cycles, and fault logs live in separate NV/flash regions (`0x76000+`) and **survive OTA updates** as long as storage layout versions match.

---

## 5. Post-OTA Verification

1. Wait ~10 s after `OAD UPDATE COMPLETE!`, then connect using **`bms_dashboard`**.
2. Verify:
   - Firmware version matches the new release.
   - Advertising Build Variant (`1` = Voltage Build, `2` = Current Build) and Product ID (`1` = IBIS) match the target.
   - Cell voltages, temperatures, saved configuration, and thresholds are intact.

---

## 6. Troubleshooting

| Symptom | Likely Cause | Fix |
|---|---|---|
| `Device not found!` | Wrong MAC, unit powered off, or another app is connected | Disconnect `bms_dashboard`/phone, power-cycle BMS if needed, re-check MAC |
| `Image rejected` right after start | Charging/Discharging active, `SOC < 30%`, active/latched fault, or version `<=` running version | Put pack in Standby with `SOC >= 30%`, clear faults, and use a higher version `.bin` (`v2`) |
| `OAD Service (FFC0) not found` | Legacy non-OAD firmware on board, or wrong service state | Flash bootloader + Dual-Image `v1.bin` via UniFlash once first |
| Firmware rolls back to previous version | Signature didn't match MCUboot key, or power cut within 5 s of reboot | Verify image is **`✔ Signed`** with the matching key and wait 10 s after reboot |
| Transfer fails with Windows BLE write error | Weak RF signal or OS MTU negotiation stall | Move PC closer to BMS, reconnect, and retry |
