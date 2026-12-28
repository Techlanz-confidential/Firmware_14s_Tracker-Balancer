/**
 * @file  bms_version.h
 * @brief The firmware's own version, the BLE protocol revision and the product id, on the air.
 *
 * Command 0x17 reads the versions back; frame 0xA9 [2] carries the protocol revision; the firmware version is
 * also in the start-up information frame 0xAD. Increase the version in every released build: the bootloader and
 * the app compare it.
 *
 * What changed (newest first):
 *   0.6.58  voltage or current build chosen in bms_build_config.h, not at run time; no reset history
 *   0.6.57  separate detect and recovery times for over- and undertemperature
 *   0.6.56  one frozen fault map (bms_faults.h), 48-byte fault records with only the relevant readings, current
 *           sensor fault, BMS faults keep the board awake, shutdown voltage, lower Sleep current, button flag in
 *           the advertising, buzzer command
 *   0.6.55  default password 12345 for the threshold reset, SW1 also saves configuration fields staged with
 *           thresholds
 *   0.6.54  faults saved at once also while connected, kept in one record over a reset, clock kept over a reset
 *           without power loss
 *   0.6.53  NTC1..NTC6 in connector order, signing key rotation, exact charge and cycle count, balancing in
 *           every 0xAF
 *   0.6.52  an open cell wire shows at once, checked every second
 *   0.6.51  pack voltage from the stack, SOC kept over a power cycle, 10 min SOC grace time
 *   0.6.50  balancing resumes after faults, SOC stays while it starts, Sleep after 120 s
 *   0.6.49  SOC corrected under load, SSB
 *   0.6.48  one fault record with start and clear time, exact samples, LiPo and LiHV detection by chemistry
 *   0.6.0   stalled-link guard, legitimate-only resets, watchdog
 */
#ifndef BMS_VERSION_H
#define BMS_VERSION_H

#include "1_Init/bms_build_config.h" /* BMS_BUILD_MODE: 1 voltage, 2 current, advertised in payload byte [16] */

#define BMS_FW_VERSION_MAJOR (0u)
#define BMS_FW_VERSION_MINOR (6u)
#define BMS_FW_VERSION_PATCH (58u)

/* Bumped whenever a frame or command layout in bms_telemetry.h changes.
 * 7: CC3-only currents (0xB4), find-my-battery command 0x1D, advertising format 3.
 * 8: 0xB3 [10..14] DIO23 cut-off causes and NTC open/short/OT/UT masks, 0xAA mask 0x3F.
 * 9: fault log record 80 bytes in five 0xAC frames (part byte 0x50..0x54), depth 125,
 *    summary status bit2 = waiting for the board clock.
 * 10: advertising format 4 adds Product ID [17] (1=IBIS, 2=Falcon, 3=Merlin);
 *     thresholds frame 0xB5 adds Pack OV/UV fields 18..23 (0x10 ACK[4]=3); fault bits 4/5.
 * 11: fault map frozen (bms_faults.h): new bits 6, 7, 9, 24..27, bit 12 is overtemperature only;
 *     fault log record 48 bytes in three 0xAC frames (part byte 0x30..0x32), depth 420, 16-bit
 *     age (0x16 lo hi 1); threshold 24 (shutdown voltage) in 0xB5 [14..15],
 *     25..28 (temperature detect and recovery times, s) in 0xB5 [16..19] (0.6.57); buzzer command 0x24,
 *     its state in 0xB3 [16]; advertising [16] bit 7 = SW1 pressed. */
#define BMS_TLM_PROTOCOL (11u)

/* Permanent product identifier, advertised in manufacturer payload byte [17].
 * Override -DBMS_PRODUCT_ID=... per product build variant; defaults to IBIS (1). */
#define BMS_PRODUCT_IBIS   (1u)
#define BMS_PRODUCT_FALCON (2u)
#define BMS_PRODUCT_MERLIN (3u)
#ifndef BMS_PRODUCT_ID
#define BMS_PRODUCT_ID BMS_PRODUCT_IBIS
#endif

#endif /* BMS_VERSION_H */
