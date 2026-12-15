# MCUboot Dual-Image Swap Bootloader (`CC2340R53`)

Standalone MCUboot bootloader branch (unrelated git history from the `basic_ble` application branches) matching the Dual-Image On-Chip OAD flash map of the Tracker BMS firmware (`VWL_Vtg_1`, `VWL_Curr_1`, `temp_VWL_Vtg_1`).

## Flash Layout

| Region | Address | Size |
|---|---|---|
| MCUboot Bootloader | `0x00000` | `0x06000` (24 KiB) |
| Primary App Slot | `0x06000` | `0x38000` (224 KiB) |
| Secondary OAD Slot | `0x3E000` | `0x38000` (224 KiB) |
| BMS NV / Fault Log | `0x76000`+ | Application-managed |

## Build & Key Configuration (`mcuboot.syscfg`)

- **Upgrade mode:** `swap` (`MCUBOOT_SWAP_USING_MOVE = 1`)
- **Signature key:** Links TI SDK `keys.c` (`root-ec-p256.pem`), matching `basic_ble`'s `imgtool` post-build signing step.
- **CCFG regulator (`mcuboot.syscfg`):** Configured as **`GLDO`** for the custom Tracker PCB (`CCFG.voltageRegulator = "GLDO"`).
  > If flashing onto a TI LaunchPad devboard (`LP-EM-CC2340R53`), change `CCFG.voltageRegulator` to `"DCDC"` in `mcuboot.syscfg` and rebuild, or use TI's DCDC hex.

## Initial Flashing (UniFlash)

1. Load **`prebuilt/mcuboot_LP_EM_CC2340R53_nortos_ticlang_GLDO.hex`** at `0x00000`.
2. Load the signed application binary **`basic_ble_v1.bin`** at **`0x06000`** *(using "Necessary sectors only" erase so MCUboot is not wiped)*.
3. Use `oad_updater.py` with `basic_ble_v2.bin` for subsequent BLE OTA updates.

## Rebuilding from Source in CCS

1. Install **SimpleLink Low Power F3 SDK** (`9.14.00.41` or compatible F3 SDK — `mcuboot_LP_EM_CC2340R53_nortos_ticlang/.project` links MCUboot sources via `COM_TI_SIMPLELINK_LOWPOWER_F3_SDK_INSTALL_DIR`).
2. Import `mcuboot_LP_EM_CC2340R53_nortos_ticlang/` in Code Composer Studio and build.
