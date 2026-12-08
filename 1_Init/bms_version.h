/**
 * @file  bms_version.h
 * @brief Firmware and telemetry protocol versions, reported by command 0x17.
 */
#ifndef BMS_VERSION_H
#define BMS_VERSION_H

/* Three version components share the configuration-summary frame with the protocol revision. */
#define BMS_FW_VERSION_MAJOR (0u)
#define BMS_FW_VERSION_MINOR (6u) /* 0.6.0: stalled-link guard, legitimate-only resets, watchdog */
#define BMS_FW_VERSION_PATCH (15u) /* 0.6.15: skyrc voltage-only discharge/rebound guards, CC1/CC2/CC3 diagnostics (0xB4) */

/* Bumped whenever a frame or command layout in bms_telemetry.h changes. */
#define BMS_TLM_PROTOCOL (6u)

#endif /* BMS_VERSION_H */
