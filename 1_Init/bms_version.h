/**
 * @file  bms_version.h
 * @brief Firmware and telemetry protocol versions, reported by command 0x17.
 */
#ifndef BMS_VERSION_H
#define BMS_VERSION_H

/* Three version components share the configuration-summary frame with the protocol revision. */
#define BMS_FW_VERSION_MAJOR (0u)
#define BMS_FW_VERSION_MINOR (6u) /* 0.6.0: stalled-link guard, legitimate-only resets, watchdog */
#define BMS_FW_VERSION_PATCH (11u) /* 0.6.11: current sense 0.12 mOhm to 327 A, DIO23 boots Low, regulator OTP images */

/* Bumped whenever a frame or command layout in bms_telemetry.h changes.
 * 7 (current build): find-my-battery command 0x1D, advertising format 3 (build byte [16]). */
#define BMS_TLM_PROTOCOL (7u)

/* Build variant, advertised in manufacturer payload byte [16] so a scanner can tell the
 * firmware families apart before connecting. Each branch family sets its own value:
 *   1 = voltage-based tracker (VWL_Vtg branches: state from cell voltages only)
 *   2 = current-sense build (prod_currsense, VWL_Curr branches)                    */
#define BMS_BUILD_VARIANT_VOLTAGE (1u)
#define BMS_BUILD_VARIANT_CURRENT (2u)
#define BMS_BUILD_VARIANT         BMS_BUILD_VARIANT_CURRENT

#endif /* BMS_VERSION_H */
