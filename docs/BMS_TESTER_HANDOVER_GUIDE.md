# BMS tester handover guide

Firmware **0.6.4** (telemetry protocol 3), branch `14_test`. Hardware: CC2340R53 development board (DC/DC version) wired to the 14S BQ76952 tracker board, as on the bench now.

## 1. What you receive

Made by `python tools/make_tester_package.py` from the validated Release build (it refuses to package a HEX that does not match its OUT):

```
BMS_TESTER_PACKAGE/
├── Firmware/
│   ├── BMS_Firmware_0.6.4.hex        program this
│   ├── BMS_Firmware_0.6.4.out        same build, for a debugger / symbols
│   └── Firmware_Version.txt          version, git commit, SHA-256 of both files
├── Dashboard/
│   ├── bms_dashboard/                PC dashboard (Python source)
│   ├── bms_compact_cli.py            frame decoder used by the dashboard; also a command-line logger
│   ├── requirements.txt              bleak==3.0.0
│   └── README.md
└── Documentation/
    ├── BMS_TESTER_HANDOVER_GUIDE.md  this file
    ├── BMS_FIRMWARE_ARCHITECTURE_AND_DEBUG_GUIDE.md
    ├── BLE_COMMUNICATION_PROTOCOL.md
    ├── BLE_AUDIT_REPORT.md
    ├── MEMORY_AND_NVM_REPORT.md
    ├── SYSCONFIG_HARDWARE_CHECK.md
    └── FIRMWARE_VALIDATION_REPORT.md
```

There is no standalone dashboard executable yet; the dashboard runs from source (below).

## 2. Flashing the firmware

Needs: TI **UniFlash 9.x** (tested install: 9.4.1) and an **XDS110** probe (the LaunchPad's on-board XDS110 or a standalone one) on the CC2340R53's SWD pins. Target: **CC2340R53**.

1. Power the board, connect the XDS110 by USB.
2. Open UniFlash → it detects the XDS110; choose device **CC2340R53**, connection **Texas Instruments XDS110 USB Debug Probe** → Start.
3. Program tab → Flash Image(s) → Browse → `Firmware/BMS_Firmware_0.6.4.hex`.
4. **Settings & Utilities → erase setting: choose the option that erases only the sectors being programmed (necessary sectors), not the entire flash / mass erase.** The board keeps its thresholds, configuration, usage counter and fault log in flash at 0x73000–0x75FFF; the HEX never writes there, but a full erase wipes them (the board then starts on defaults, which is safe but loses history).
5. Load Image. UniFlash programs and verifies. A "verify" pass compares flash with the file.
6. Power-cycle the board (or press reset).

Command line (UniFlash `dslite`, same probe). `dslite` takes its erase setting from a settings file exported from the UniFlash GUI (`-l`; the file name below is an example):

```powershell
C:\ti\uniflash_9.4.1\dslite.bat --mode flash -c CC2340R53.ccxml -l uniflash_settings.ufsettings -f -v Firmware\BMS_Firmware_0.6.4.hex
```

`CC2340R53.ccxml` is in the firmware project's `targetConfigs/` folder.

**Check that programming worked:** the board advertises as **VouwlBatt** within a few seconds (any BLE scanner, e.g. nRF Connect); after connecting, the dashboard's Board card shows **Firmware 0.6.4 · protocol 3**.

## 3. Running the dashboard

Needs: Windows 10/11 with a Bluetooth LE adapter (built-in or USB, BT 4.0+), **Python 3.10 or newer** (tested 3.11) with Tk (included in the python.org installer), and `bleak` 3.0.0.

```powershell
cd Dashboard
python -m pip install -r requirements.txt
python bms_dashboard
```

1. The window scans automatically; the board appears as `VouwlBatt  <address>  <RSSI> dBm · SOC … · <stack V>` (the advert summary).
2. Pick it and press **Connect**. The pill turns green; the dashboard reads the configuration, the fault log and the board clock automatically.
3. **Live telemetry tab:** 14 cell voltages (red = 0 mV: open wire), pack voltage (PACK pin), SOC (after 20 valid samples), battery chart state, temperatures (TS2 is not fitted/measured), MCU uptime, heap, notification failures. "Simulated current" is **not a measurement** (no shunt read yet).
4. **Faults and recovery tab:** AFE fault chips (red = active now, amber = seen since boot), board faults, recovery card (telemetry age, AFE engine, I2C reopens, disconnects with reason, stalled-link drops, reset register, last self-reset, watchdog).
5. Pairing: none needed (no bonding).

## 4. How to read faults and resets

| Dashboard field | Meaning | Action |
|---|---|---|
| Faults chips red | BQ76952 protection active now (OV, UV, OT ...) | check cells / temperatures |
| Telemetry "no frame for N s" (red) | no notification arrived for > 3 s | see §5 |
| Cells "STALE: …" (amber) | no complete cell set for > 6 s (normal for a few seconds while the fault log is being read after connecting) | wait; if it stays, §5 |
| Last BLE disconnect / Disconnects | why the previous link ended (0x08 radio lost, 0x13 PC closed, 0x16 board closed it) | — |
| Stalled-link drops > 0 | the board found the link stuck (nothing accepted for 10 s) and dropped it | report it with the time |
| Reset register | why the MCU last started: power-on, reset pin, **watchdog** (BLE task stopped for 20 s), **firmware** (see next row), debugger | report watchdog resets |
| Last self-reset | the firmware reset itself and why: BLE stack assert (cause), link the stack would not end, BLE start-up failure | report it; these are the only reasons the firmware resets |
| Watchdog | "armed (20 s)" is normal | "NOT armed" → report |

## 5. Troubleshooting the link

| Symptom | Try |
|---|---|
| Board not in the scan list | power and flashing (advertising starts ~1 s after boot); move closer; restart the scan; turn the PC's Bluetooth off and on |
| "Connection failed" | retry once; close other apps connected to the board (phone); remove the device from Windows Bluetooth settings if it was ever paired |
| Connected but no data | wait 5 s; disconnect/connect; check "Notification failures" |
| Frequent disconnects | note "Last BLE disconnect" reason and RSSI; try a USB BT adapter on an extension cable; disable Bluetooth power saving in Device Manager |
| Values look wrong | compare pack voltage vs sum of cells; check the AFE card (AFE state, failed transactions) |

## 6. Recommended test sequence

1. Flash, power-cycle, confirm "Reset register: power-on" or "reset pin", "Last self-reset: none recorded", "Watchdog: armed".
2. Connect for 60 minutes: telemetry never stale, notification failures stay 0, heap minimum > 2 KB (Heap row, Board telemetry card).
3. Disconnect/reconnect 10 times: values clear on disconnect, return within ~2 s.
4. Walk out of range and back: link ends with 0x08, board advertises again, reconnect works.
5. While connected, disable the PC's Bluetooth adapter for 2 minutes and re-enable: the board must advertise again; note "Stalled-link drops" and "Last self-reset".
6. Leave unconnected 5 minutes (low power), then connect: readings resume.
7. Record every reset with the dashboard's Reset register and Last self-reset text.

## J12 indicator check for firmware 0.6.4

1. Power up without pressing SW1. Both OTP-configured rails start at 3.3 V. The firmware requests REG2 off on the first service pass after 1.5 s of BMS uptime. REG1 should stay at 3.3 V throughout.
2. In Standby, press and release SW1. Check REG2 and DIO20 together. After the guarded ON completes and the STM8 has had 1.8 s to boot, expect a 50-byte 14S LOAD at 9600 baud, 8N2. The first frame selects screen 0. Another press advances the screen and restarts the timer.
3. After 10 s from the most recent awake button press (including receiver boot time), the next service pass parks TX and requests REG2 off. A five-second data refresh leaves that deadline unchanged. Check both the rail and the displayed data.
4. Disconnect BLE and let the state chart reach Sleep. Tap SW1, or hold it across wake, then release. The board should enter Standby with REG2 off and no UART traffic. A separate press now opens the display window.

Frame 0xAB reports the AFE command outcome and commanded rail state. A scope or meter on REG2 verifies the physical rail. The firmware uses volatile REG12_CONTROL writes, with 0xDD for ON and 0xCD for OFF. A sealed AFE or an unexpected REG1 configuration can refuse a request.
