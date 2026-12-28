# 15. Build configuration

## Voltage or current

One line in [bms_build_config.h](../../1_Init/bms_build_config.h):

```c
#define BMS_BUILD_MODE BMS_BUILD_VOLTAGE     /* or BMS_BUILD_CURRENT */
```

Then **Rebuild** in CCS. Instead of changing the line you can define `BMS_BUILD_MODE=2u` in the predefined symbols of the project.

In the code this becomes `BMS_CURRENT_SENSING`, 0 or 1:

```c
if (BMS_CURRENT_SENSING)          /* a constant: the compiler removes the dead branch */
{
    BmsCore_StepCurrent(reading, tick);
}
```

An `if` and not an `#if`: the unused branch is still compiled, so a typing error in it is found in either build. `#if` is used only where a variable does not exist in one build. All uses:

| File | What differs |
|---|---|
| `bms_models.c`, `bms_chart.c` | which estimator, which detection |
| `bms_core.c` | overcurrent and sensor check |
| `bq76952_sm.c` | OCC, OCD1, OCD2 enabled; CC3 read |
| `bms_telemetry.c` | thresholds 12..17, current in `0xA7`, command `0x23` |
| `bms_advertise.c` | current, algorithm number |
| `bms_config.c` | field 39 |
| `bms_fault_log.c`, `app_main.c` | current snapshot, calibration table |

### Is the right one running?

- Advertising byte 16, lower 7 bits: 1 or 2. The dashboard shows "voltage build" or "current build".
- Configuration field 39.
- In the map file: `rtDW_soccur` exists only in the current build.

### Changing a board from one to the other

Flash the other image. All settings, limits, calibration, cycles and the log stay. The SOC starts from the last displayed value if the voltage fits. Going from current to voltage switches **all overcurrent protection off** (chapter 7).

## 12 or 14 cells

`BMS_BOARD_CELLS` in [bms_board.h](../../1_Init/bms_board.h). The 14S board has another MCU (CC2340R53), so the device in the CCS project and in the SysConfig file must be changed, too. Then change `BOARD_CELLS` in [features.py](../../tools/bms_dashboard/features.py) for the dashboard.

| | 12S | 14S |
|---|---|---|
| Cells | fixed, 12 | 1 .. 16 can be configured, factory 14; log and frames show 14 |
| Factory pack | LiHV, 22,000 mAh | LiPo, 30,000 mAh |
| Thermistor 2 on | DDSG | TS2 |
| The AFE can switch the board off | yes | no |

## Optional features

[bms_features.h](../../6_SOC_Indicator/bms_features.h): display, active balancer, passive balancing, median filter of the frames, SW1 test commands, pack gain calibration.

## Build and check

```text
CCS: Project > Rebuild (Release)
python tools/check_nvm_layout.py --build Release
python tools/hosttest/run.py
python tools/make_study_reference.py        chapters 11, 12B and 17
```

`Release` and `Debug` are made by CCS. Never edit files there: they are written again. Options belong into `.cproject`, pins into `IBIS_Trkr_Main.syscfg`.

| Output | For |
|---|---|
| `IBIS_Trkr_Main.hex` | cable: bootloader and firmware |
| `IBIS_Trkr_Main_v2.bin` | update over Bluetooth, after signing with your own key, see the [OTA guide](../OTA_GUIDE.md) |

Active versions: SDK 9.23.00.27, SysConfig 1.26.4, TI Arm Clang 5.1.1 LTS, `-Oz -flto`.
