# SysConfig against the schematic

Sources: tracker schematic screenshots (`Schematic_Png_Screenshots`, sheets "BQ76952", "MCU + CAN Bridge", "NTC & Shunt Interface", "I2C Conn. (Display PCB)", "Cell Voltage Conn."), CC2340R53 pinout as labelled on U5 (CC2340R53N0RKPR), `basic_ble.syscfg`, generated `Release/syscfg/ti_drivers_config.c`.

Current bench setup (user): the tracker's own MCU is bypassed; an **external CC2340R53 development board** (DC/DC inductor fitted) is wired to the BQ76952 using the tracker's pin assignments. The firmware has always been tested this way.

## Configured pins

| Function | SysConfig | Tracker schematic (U5) | Firmware | Status |
|---|---|---|---|---|
| I2C SDA to BQ76952 | `CONFIG_I2C_BMS` SDA = DIO0_A5, 100 kHz | pin 22 DIO0_A5 → SDA; 10 k pull-up (R33/R34) to +3.3V_uC | `bq76952_sm.c` | Matches |
| I2C SCL to BQ76952 | SCL = DIO25_A6 | pin 21 DIO25_A6 → SCL | `bq76952_sm.c` | Matches |
| ALERT from BQ76952 | `CONFIG_GPIO_ALERT_IN` DIO5_A2, pull-up, falling edge | pin 29 DIO5_A2 → ALERT (BQ76952 pin 25) | `bms_core.c` (parked in low power) | Matches |
| SW1 push button | `CONFIG_GPIO_PUSH_IN` DIO2_A3, pull-up, falling edge | pin 24 DIO2_A3 → PUSH_SW; R55 10 k to +3.3V_uC, C62 100 nF, SW1 to GND | `bms_core.c` | Matches (internal pull-up in parallel with R55: harmless) |
| SWD | default | pins 11/12 DIO16_SWDIO / DIO17_SWDCK → J3 PROG | — | Matches |
| 32.768 kHz crystal | `device.srcClkLF = "LF XOSC"` (now explicit) | Y2 on DIO3_X32N / DIO4_X32P | Power driver | Matches |
| 48 MHz crystal | default HFXT | Y1 on X48P/X48N | | Matches |
| Voltage regulator | `device.voltageRegulator` from `bmsBoard`: DEVBOARD → DCDC (current), TRACKER_PCB → GLDO | U5 pin 30 DCDC **not connected**, pin 28 VDDD not connected, VDDR pins 1/34 with C34 10 µF | Board_init | **Changed (explicit)**: was the implicit LaunchPad default DCDC |
| Hardware watchdog | `CONFIG_WATCHDOG0`, 20 s (new) | internal | `bms_recovery.c` | Added |

## BQ76952 wiring checked against firmware

| Item | Schematic | Firmware | Status |
|---|---|---|---|
| Cell inputs | Cell1+..Cell12+ → VC1..VC12, Unused_1/2 → VC13/VC14 (tied down via R23/R24 0 Ω, R4/R5 not fitted), Cell13+ → VC15, Cell14+ → VC16 | thresholds default `cellMap` 0xCFFF (cells on VC1..12, 15, 16) | Matches |
| NTC inputs | TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG → ADC_IN1..ADC_IN6 → J6..J11 | NTC order TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG; TS2 not measured (mask 0x3D) | Matches |
| MCU supply | REG1 → R29 0 Ω → +3.3V_uC | the engine never changes REG1; a REG2 request is refused unless REG12 Config shows REG1 on at 3.3 V (0x0D) | Matches |
| Load supply | REG2 → R32 0 Ω → +3.3V_LOAD (buzzer J14, display J12) | REG2 command 0x15 (guarded) | Matches |
| I2C address | 0x08 (7-bit), no CRC | `bq76952_sm.c` | Matches |

On the dev board the MCU is **not** powered from REG1 (memory of earlier bench notes): the AFE can reset or shut down while the MCU keeps running; the engine re-probes.

## Tracker signals with no firmware/SysConfig assignment (not changed; flag for confirmation)

| U5 pin | Net | Drives | Risk if left unconfigured | Recommendation |
|---|---|---|---|---|
| 33 DIO7_A0 | R39 10 k → Q4 BC847 base → buzzer J14 (on +3.3V_LOAD) | buzzer | no base pull-down; buzzer only powered while REG2 is on | when the buzzer is ported, configure as output low; confirm |
| 4 DIO10 | R46 1 k → EN (J2 pin 18, cell terminal connector) | external enable | unknown | confirm what EN switches |
| 15 DIO20_A11 | R40 470 Ω → UART_RX (TP RX1) | display / indicator UART | none while unused | used by the SOC display UART (`BMS_SOC_DISPLAY_UART`, compiled out) |
| 18 DIO22_A9 | R54 470 Ω → UART_TX (TP TX1) | UART | none while unused | confirm direction naming (net named from the peer's side?) |
| 19 DIO23_A8 | R56 470 Ω → MOS_SW → Q3 2N7002 → Q2 IRF7324 pair on Cell1+ | cell-measurement switch | MOSFET state defined by R19/R22 pull-ups while the pin floats | confirm intended default; do not drive until confirmed |
| 23 DIO1_A4 | not connected | — | — | — |

These are deliberately left as they are: changing them without knowing the dev-board wiring (the tracker MCU is bypassed) could drive something that is not on the tracker.

## Checks still needed on hardware

* Dev board: confirm it really has the DC/DC inductor (DCDC). Before running on the tracker PCB set `bmsBoard = "TRACKER_PCB"` (GLDO).
* Confirm the dev board's DIO0/DIO25/DIO2/DIO5 are the wires to the AFE and SW1 (as on the tracker).
* RF: the tracker uses a chip antenna (AE1 AMCA31-2R450G, L2 2.8 nH, C42/C46 1.5 pF); the radio settings are TI's LaunchPad defaults. Range is Not verified.
