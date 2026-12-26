# BMS Over-the-Air (OTA / OAD) Firmware Update Guide

This guide explains how to update the **IBIS / Tracker BMS (CC2340R53)** over BLE using `oad_updater.py`.  
It applies to the 12S branch (`VWL_12S_VTG_Prod`) and to both 14S branches (`VWL_VTG_Prod`, `VWL_CURR_Prod`).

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
   The BMS must already have MCUboot (`0x00000`) and a Dual-Image OAD application (`0x06000`) programmed via UniFlash/CCS (`Release/IBIS_Trkr_Main.hex` or `Release/IBIS_Trkr_Main_v1.bin`).
   From firmware 0.6.53 this has to be the bootloader with the key store (project `mcuboot_standalone`, not in this repository: `prebuilt/mcuboot_CC2340R53_GLDO_aws_keystore.hex`), see Section 7.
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
- `IBIS_Trkr_Main_v1.bin` — the firmware version (e.g. `0.6.53`), for **initial wire flashing at `0x6000`**.
- `IBIS_Trkr_Main_v2.bin` — the same code with the next version (e.g. `0.6.54`), for **BLE OTA upload** via `oad_updater.py`.

> **CCS signs both with TI's public sample key** (`root-ec-p256.pem`). Firmware 0.6.53 and later refuses such an image over BLE. Sign it with your own L2 private key first: set `OAD_SIGNING_KEY` to its `.pem` before starting `oad_updater.py`, or sign it with AWS KMS. Wire flashing works with either.

> **Tip:** Make sure you build the branch you actually intend to deploy (12S: `VWL_12S_VTG_Prod`, 14S: `VWL_VTG_Prod` or `VWL_CURR_Prod`) before uploading `Release/IBIS_Trkr_Main_v2.bin`.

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
   - Select `Release/IBIS_Trkr_Main_v2.bin` (or your newer signed `.bin`).
   - Confirm the info line shows **`Magic: OK`**, the expected **`Version`**, and **`✔ Signed`**.
   - Leave **OAD Version (`Major.Minor.Rev`)** as auto-filled from the file header so the pre-signed signature stays intact.
4. **Start the Transfer:**
   - Click **Start OAD Update** and confirm the dialog.
   - **Do NOT power off or disconnect the battery** while uploading.
5. **Reboot & Automatic Swap Verification:**
   - Once blocks reach `100%`, the tool sends `Enable Image (0x04)`.
   - The BMS resets, MCUboot verifies the ECDSA-P256 / SHA-256 signature and swaps the new image into primary flash (~5–15 s).
   - After boot, leave power connected for at least **5–10 seconds** so the firmware marks the new image confirmed (`image_ok`) and does not revert on the next reset.

> **Note on Key Rotation card:** see Section 7. Leave it alone while the signing key does not change.

---

## 4. Releasing a Newer Version (Subsequent OTAs)

If your board is already running `0.6.33` and you need to push a newer OTA:
- **Recommended (CCS Release build):** Update `BMS_FW_VERSION_*` in `1_Init/bms_version.h` and `ble.mcubootSignVersion1` / `ble.mcubootSignVersion2` in `IBIS_Trkr_Main.syscfg` (e.g. `0.6.34` / `0.6.35`), run a clean Release build, and flash `Release/IBIS_Trkr_Main_v2.bin`.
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
| The upload reaches 100 % and the board restarts, but the **old version** still runs | The image is not signed with the key the board uses now (TI sample key, or the key before a rotation). The board erased it | Sign it with the current L2 key. Always compare the version after an update |

---

## 7. Signing Keys and Key Rotation

Two keys, both ECDSA P-256. Only public keys are in the firmware and in this repository.

| Key | Signs | Where its public key is |
|---|---|---|
| **L1 root** | only the announcement of a new L2 key | `3_BLE/Security/root_public_key.h`, fixed |
| **L2 firmware** | the firmware images | flash: `0x7F800`, copy at `0x7F000`; factory default in `3_BLE/Security/public_key_bytes.h` and in the bootloader's `keys.c` |

**Changing the L2 key over BLE** (service `0xFFB0`, write `0xFFB1`, status `0xFFB2`; the **Key Rotation** card of `oad_updater.py`):

1. Send the packet: 2-byte length (little endian), key version (4 bytes, big endian, higher than the last one), new public key (64 bytes), and the L1 signature (DER) over those 68 bytes. The MTU must be at least 160. Same safety conditions as an OTA.
2. Status `0x00`: accepted, and waiting in RAM. Nothing has changed yet. A power cycle, or an image signed with the old key, drops it.
3. Without restarting the board, upload an image signed with the **new** key. When it has arrived and its signature fits, the new key is stored and the board restarts into the image.

| Status | Meaning |
|---|---|
| `0` | Accepted, now send the image |
| `1` | Wrong length |
| `2` | The key version is not higher than the stored one |
| `3` | Not signed by the L1 root key |
| `4` | Flash error |
| `5` | Not allowed now: not in Standby, SOC under 30 %, or a fault |

**If the first image with the new key does not start,** MCUboot goes back to the old image. For this the key store keeps the previous key (`0x100` after the current one), and the bootloader accepts it only for going back. This needs the bootloader of 25 December 2026 or later; older ones keep the image that does not start. The image flashed by wire must be signed with your L2 key too, otherwise there is nothing the bootloader may go back to.

**A new factory default key** has to be set in the bootloader and in every firmware: `python update_pubkey.py <public.pem> <firmware folder ...>` in the bootloader project does both.
