# SysConfig against the schematic

Sources: tracker schematic screenshots (`Schematic_Png_Screenshots`, sheets "BQ76952", "MCU + CAN Bridge", "NTC & Shunt Interface", "I2C Conn. (Display PCB)", "Cell Voltage Conn."), CC2340R53 pinout as labelled on U5 (CC2340R53N0RKPR), `IBIS_Trkr_Main.syscfg`, generated `Release/syscfg/ti_drivers_config.c`.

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
| Buzzer, MOS_SW, EN, UART pins | see below | | | **Configured** |

## BQ76952 wiring checked against firmware

| Item | Schematic | Firmware | Status |
|---|---|---|---|
| Cell inputs | Cell1+..Cell12+ → VC1..VC12, Unused_1/2 → VC13/VC14 (tied down via R23/R24 0 Ω, R4/R5 not fitted), Cell13+ → VC15, Cell14+ → VC16 | thresholds default `cellMap` 0xCFFF (cells on VC1..12, 15, 16) | Matches |
| NTC inputs | TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG → ADC_IN1..ADC_IN6 → J6..J11 | NTC order TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG; TS2 not measured (mask 0x3D) | Matches |
| MCU supply | REG1 → R29 0 Ω → +3.3V_uC | the engine never changes REG1; a REG2 request is refused unless REG12 Config shows REG1 on at 3.3 V (0x0D) | Matches |
| Load supply | REG2 → R32 0 Ω → +3.3V_LOAD (buzzer J14, display J12) | REG2 command 0x15 (guarded) | Matches |
| I2C address | 0x08 (7-bit), no CRC | `bq76952_sm.c` | Matches |

On the dev board the MCU is **not** powered from REG1 (memory of earlier bench notes): the AFE can reset or shut down while the MCU keeps running; the engine re-probes.

## Remaining tracker nets, now configured (user, 2026-12-03: "configure those pins as well, I am using the CC2340R53 dev board only")

Board initialization sets the GPIO defaults. The indicator driver subsequently controls DIO20. Each state was chosen so it cannot fight the **LP-EM-CC2340R53** either (TI board file `LP_EM_CC2340R53.syscfg.json`): DIO10 is the LaunchPad's **BTN-1 to GND**, DIO20/DIO22 are the **XDS110 back-channel UART** (MCU TX / RX), DIO7 and DIO23 are header pins only. SysConfig's "Connected to hardware" warnings for DIO10/20/22 are this board data and are expected.

| U5 pin | Net (tracker) | LaunchPad | SysConfig | State | Why |
|---|---|---|---|---|---|
| 33 DIO7 | R39 10 k → Q4 BC847 → buzzer J14 (+3.3V_LOAD) | header | `CONFIG_GPIO_BUZZER` | output **low** | buzzer firmly off (buzzer feature not ported) |
| 19 DIO23 | R56 470 Ω → MOS_SW → Q3 2N7002 → Q2 IRF7324 pair on Cell1+ | header | `CONFIG_GPIO_MOS_SW` | output **high** | same as the hardware default (R19 100 k pulls MOS_SW up to Cell1+: switch ON); low would cut Cell1+ |
| 4 DIO10 | R46 1 k → EN (J2 pin 18, cell terminal connector) | BTN-1 to GND | `CONFIG_GPIO_CELL_EN` | input, **pull-down**, not driven | EN function not shown on the sheets: defined low without contention; must never drive high (BTN-1 would short it) |
| 15 DIO20 | R40 470 Ω → SOC display STM8 RX (powered from REG2) | XDS110 UART RX (MCU TX) | `CONFIG_GPIO_UART2_SOC_TX` | TX only, high impedance between sessions | TX is parked immediately after board initialization and before each REG2 OFF request |
| 18 DIO22 | R54 470 Ω ← UART_TX test point | XDS110 UART TX (MCU RX) | `CONFIG_GPIO_UART_RX_IDLE` | input, **pull-up** | UART idle level |
| 23 DIO1 | not connected | header | — | TI default (no direction) | — |

SOC display UART: `bmsSocDisplayUart` in `IBIS_Trkr_Main.syscfg` must equal `BMS_SOC_DISPLAY_UART` in `6_SOC_Indicator/bms_features.h` (both enabled in 0.6.3). SysConfig generates `CONFIG_UART2_SOC` on DIO20 with a 64-byte TX ring. The driver sends one 50-byte 14S LOAD at 9600 baud, 8N2. A mismatch stops the build (`#error` in `bms_soc_display.c` either way).

**Hardware note (MOS_SW):** R19 pulls MOS_SW to **Cell1+**, not to the 3.3 V rail. With the MCU holding DIO23 at 3.3 V, a full cell (4.2 V) pushes about (4.2 − 3.3) / 100 kΩ ≈ 9 µA into the pin from cell 1 only (~80 mAh/year at 4.2 V, none below 3.3 V). Left undriven it would still be ~4 µA through the pin's protection diode. Worth a look by the hardware designer (e.g. R19 to +3.3V_uC).

## Checks still needed on hardware

* Dev board: confirm it really has the DC/DC inductor (DCDC). Before running on the tracker PCB set `bmsBoard = "TRACKER_PCB"` (GLDO).
* Confirm the dev board's DIO0/DIO25/DIO2/DIO5 are the wires to the AFE and SW1 (as on the tracker).
* RF: the tracker uses a chip antenna (AE1 AMCA31-2R450G, L2 2.8 nH, C42/C46 1.5 pF); the radio settings are TI's LaunchPad defaults. Range is Not verified.
