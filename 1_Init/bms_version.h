/**
 * @file  bms_version.h
 * @brief Firmware and telemetry protocol versions, reported by command 0x17.
 */
#ifndef BMS_VERSION_H
#define BMS_VERSION_H

/* Three version components share the configuration-summary frame with the protocol revision. */
#define BMS_FW_VERSION_MAJOR (0u)
#define BMS_FW_VERSION_MINOR (6u) /* 0.6.0: stalled-link guard, legitimate-only resets, watchdog */
#define BMS_FW_VERSION_PATCH (30u) /* 0.6.30: production build: DIO23 OT/UT on all six NTCs (open/short ignored), TS2 on, 3 s SW1 config confirm, OAD gates on */

/* Bumped whenever a frame or command layout in bms_telemetry.h changes.
 * 7: CC3-only currents (0xB4), find-my-battery command 0x1D, advertising format 3.
 * 8: 0xB3 [10..14] DIO23 cut-off causes and NTC open/short/OT/UT masks, 0xAA mask 0x3F. */
#define BMS_TLM_PROTOCOL (8u)

/* Build variant, advertised in manufacturer payload byte [16] so a scanner can tell the
 * firmware families apart before connecting. Each branch family sets its own value:
 *   1 = voltage-based tracker (VWL_Vtg branches: state from cell voltages only)
 *   2 = current-sense build (prod_currsense)                                       */
#define BMS_BUILD_VARIANT_VOLTAGE (1u)
#define BMS_BUILD_VARIANT_CURRENT (2u)
#define BMS_BUILD_VARIANT         BMS_BUILD_VARIANT_VOLTAGE

#endif /* BMS_VERSION_H */
