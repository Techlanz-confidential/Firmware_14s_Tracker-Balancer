/**
 * @file  bms_version.h
 * @brief Firmware and telemetry protocol versions, reported by command 0x17.
 */
#ifndef BMS_VERSION_H
#define BMS_VERSION_H

/* Three version components share the configuration-summary frame with the protocol revision. */
#define BMS_FW_VERSION_MAJOR (0u)
#define BMS_FW_VERSION_MINOR (6u) /* 0.6.0: stalled-link guard, legitimate-only resets, watchdog */
#define BMS_FW_VERSION_PATCH (32u) /* 0.6.32: fault log: 80-byte full-snapshot records (all cells, all NTCs, current) in a 125-slot flash ring at 0x79000, written only with a set clock */

/* Bumped whenever a frame or command layout in bms_telemetry.h changes.
 * 7: CC3-only currents (0xB4), find-my-battery command 0x1D, advertising format 3.
 * 8: 0xB3 [10..14] DIO23 cut-off causes and NTC open/short/OT/UT masks, 0xAA mask 0x3F.
 * 9: fault log record 80 bytes in five 0xAC frames (part byte 0x50..0x54), depth 125,
 *    summary status bit2 = waiting for the board clock.
 * 10: advertising format 4 adds Product ID [17] (1=IBIS, 2=Falcon, 3=Merlin);
 *     thresholds frame 0xB5 adds Pack OV/UV fields 18..23 (0x10 ACK[4]=3); fault bits 4/5. */
#define BMS_TLM_PROTOCOL (10u)

/* Build variant, advertised in manufacturer payload byte [16] so a scanner can tell the
 * firmware families apart before connecting. Each branch family sets its own value:
 *   1 = voltage-based tracker (VWL_Vtg branches: state from cell voltages only)
 *   2 = current-sense build (prod_currsense)                                       */
#define BMS_BUILD_VARIANT_VOLTAGE (1u)
#define BMS_BUILD_VARIANT_CURRENT (2u)
#define BMS_BUILD_VARIANT         BMS_BUILD_VARIANT_VOLTAGE

/* Permanent product identifier, advertised in manufacturer payload byte [17].
 * Override -DBMS_PRODUCT_ID=... per product build variant; defaults to IBIS (1). */
#define BMS_PRODUCT_IBIS          (1u)
#define BMS_PRODUCT_FALCON        (2u)
#define BMS_PRODUCT_MERLIN        (3u)
#ifndef BMS_PRODUCT_ID
#define BMS_PRODUCT_ID            BMS_PRODUCT_IBIS
#endif

#endif /* BMS_VERSION_H */
