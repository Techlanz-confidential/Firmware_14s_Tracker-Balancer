/**
 * @file  bms_version.h
 * @brief Firmware and telemetry protocol versions, reported by command 0x17.
 */
#ifndef BMS_VERSION_H
#define BMS_VERSION_H

/* Three version components share the configuration-summary frame with the protocol revision. */
#define BMS_FW_VERSION_MAJOR (0u)
#define BMS_FW_VERSION_MINOR (6u) /* 0.6.0: stalled-link guard, legitimate-only resets, watchdog */
#define BMS_FW_VERSION_PATCH (55u) /* 0.6.55: default password 12345 for the threshold reset, SW1 also saves configuration fields staged with thresholds; 0.6.54: faults saved at once also while connected, kept in one record over a reset, clock kept over a reset without power loss; 0.6.53: NTC1..NTC6 in connector order, signing key rotation, exact charge and cycle count, balancing in every 0xAF; 0.6.52: an open cell wire shows at once, checked every second; 0.6.51: pack voltage from the stack, SOC kept over a power cycle, 10 min SOC grace time; 0.6.50: balancing resumes after faults, SOC stays while it starts, Sleep after 120 s; 0.6.49: SOC corrected under load, SSB; 0.6.48: one fault record with start and clear time, exact samples, LiPo and LiHV detection by chemistry */

/* Bumped whenever a frame or command layout in bms_telemetry.h changes.
 * 7: CC3-only currents (0xB4), find-my-battery command 0x1D, advertising format 3.
 * 8: 0xB3 [10..14] DIO23 cut-off causes and NTC open/short/OT/UT masks, 0xAA mask 0x3F.
 * 9: fault log record 80 bytes in five 0xAC frames (part byte 0x50..0x54), depth 125,
 *    summary status bit2 = waiting for the board clock.
 * 10: advertising format 4 adds Product ID [17] (1=IBIS, 2=Falcon, 3=Merlin);
 *     thresholds frame 0xB5 adds Pack OV/UV fields 18..23 (0x10 ACK[4]=3); fault bits 4/5. */
#define BMS_TLM_PROTOCOL (10u)

/* Algorithm, chosen at run time by the configuration field buildMode and advertised in
 * manufacturer payload byte [16]. BMS_BUILD_VARIANT is the factory default:
 *   1 = voltage: state and SOC from the cell voltages, current reads 0
 *   2 = current: state from CC3, SOC by coulomb counting (needs the shunt)          */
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
