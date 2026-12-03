/**
 * @file  bms_version.h
 * @brief Firmware and telemetry protocol versions, reported by command 0x17.
 */
#ifndef BMS_VERSION_H
#define BMS_VERSION_H

/* Three version components share the configuration-summary frame with the protocol revision. */
#define BMS_FW_VERSION_MAJOR (0u)
#define BMS_FW_VERSION_MINOR (6u) /* 0.6.0: stalled-link guard, legitimate-only resets, watchdog */
#define BMS_FW_VERSION_PATCH (2u) /* 0.6.1: tracker pins configured; 0.6.2: fault log 44 records */

/* Bumped whenever a frame or command layout in bms_telemetry.h changes. */
#define BMS_TLM_PROTOCOL (3u)

#endif /* BMS_VERSION_H */
