/**
 * @file  bms_advertise.h
 * @brief Pack summary in the advertising data, BLE task only.
 *
 * Advertising data (31 of the 31 legacy bytes):
 *   flags (3) | 16-bit UUID 0xFFF0 (4) | manufacturer data (4 + 20)
 * The flags and UUID are the same as SysConfig's advData1; the scan response
 * (name, TX power, connection interval) is left exactly as SysConfig made it.
 *
 * Manufacturer data, company 0xFFFF (Bluetooth SIG: development use; replace
 * with an assigned identifier before shipping), payload little endian:
 *   [0]      format version (5; format 4 had no [18..19]; format 3 had no [17..19]; format 2 had no [16..19])
 *   [1]      bits 3..0 chart state (BmsModel_Result.batteryState, 15 = unknown)
 *            bit 4 a BMS fault is active (BMS_FAULT_MASK_BMS)
 *            bit 5 REG2 commanded on
 *            bit 6 AFE not measuring (engine not in RUN)
 *            bit 7 measurements present
 *   [2]      SOC percent, 0xFF until the estimator is ready
 *   [3..4]   stack, 10 mV
 *   [5..6]   current, 10 mA signed; 0x8000 = not measured (no shunt here)
 *   [7]      coldest measured NTC, whole degC signed; 0x80 unknown
 *   [8]      hottest measured NTC
 *   [9..10]  lowest used cell, mV
 *   [11..12] highest used cell, mV
 *   [13..14] active faults, bits 0..15 of the fault map (bms_faults.h)
 *   [15]     peripheral fault byte (as telemetry 0xAA[15])
 *   [16]     bits 6..0 algorithm (BMS_BUILD_MODE): 1 voltage, 2 current
 *            bit 7 wkButtonFlag: SW1 is held or was pressed in the last 5 s
 *   [17]     product ID (bms_version.h BMS_PRODUCT_ID): 1 IBIS, 2 Falcon, 3 Merlin
 *   [18..19] capacity in mAh / 10, uint16 little endian (e.g. 22000 mAh -> 2200 = 0x0898 -> 0x98, 0x08)
 *
 * Publishing uses TI's prepare/load on the existing set (gap_advertiser.h):
 * only while no central is connected, only when the payload changed, at most
 * every BMS_ADV_MIN_PERIOD_MS. Our buffer is edited only between prepare and
 * load. A failed load is aborted at once so the app's own advertising start
 * and stop are never blocked, and the set is enabled again if prepare had
 * disabled it.
 */
#ifndef BMS_ADVERTISE_H
#define BMS_ADVERTISE_H

#include <stdbool.h>
#include <stdint.h>

#include "2_AFE_Layer/bq76952_sm.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BMS_ADV_PAYLOAD_LEN    (20u)
#define BMS_ADV_DATA_LEN       (31u)
#define BMS_ADV_FORMAT_VERSION (5u)
#define BMS_ADV_COMPANY_ID     (0xFFFFu)
#define BMS_ADV_MIN_PERIOD_MS  (2000u)
#define BMS_ADV_NAME_MAX       (20u)
#define BMS_ADV_INTERVAL_FAST  (160u)  /* x 0.625 ms = 100 ms, as SysConfig advParams1 */
#define BMS_ADV_INTERVAL_SLOW  (8000u) /* 5 s: a phone may need several of these to find the board */
/* Slow: payload at most once per 5 s, so a phone scanning many packs sees fresh data. */
#define BMS_ADV_SLOW_PERIOD_MS (5000u)

typedef struct
{
    uint16_t published; /**< Loads accepted (saturating).                 */
    uint16_t failures;  /**< Prepare or load refused (saturating).        */
    uint16_t reenables; /**< Set enabled again after an aborted load.     */
    uint8_t lastStatus; /**< Last non-SUCCESS stack status, 0 if none.    */
    uint8_t attached;   /**< 1 once the advertising handle is known.      */
    uint8_t slow;       /**< 1 while the slow interval is applied.        */
} BmsAdv_Stats;

/** @brief Pure: the 20-byte payload for @p r (NULL: no reading yet). */
void BmsAdv_Encode(uint8_t out[BMS_ADV_PAYLOAD_LEN], const BmsAfe_Reading *r, uint8_t periphFaults,
                   uint16_t capacityMah);

/** @brief BLE task, after the advertising set is created. */
void BmsAdv_Attach(uint8_t advHandle);

/**
 * @brief BLE task, periodically: publish the payload if it changed.
 * @param connected true while any central is connected (nothing is done).
 */
void BmsAdv_Service(const BmsAfe_Reading *r, uint8_t periphFaults, uint16_t capacityMah, bool connected,
                    uint32_t nowMs);

/**
 * @brief BLE task, on link termination before re-enabling advertising: immediately load fast interval,
 *        any pending scan-response name, and the live Format 5 payload without rate-limit holdoff.
 */
void BmsAdv_RefreshNow(const BmsAfe_Reading *r, uint8_t periphFaults, uint16_t capacityMah, uint32_t nowMs);

/* Copy advertising publication counters for the diagnostics page. */
void BmsAdv_GetStats(BmsAdv_Stats *out);

/**
 * @brief BLE task: the device name for the scan response (as SysConfig's:
 *        name, TX power, preferred connection interval 100..130 ms). Published
 *        with the same prepare/load rules, only while no central is connected.
 * @param name printable, 1..BMS_ADV_NAME_MAX characters.
 */
void BmsAdv_SetName(const char *name);

/** @brief True when advertising has not hit sustained consecutive radio/stack failures. */
bool BmsAdv_Healthy(uint8_t *lastStatus);

/**
 * @brief BLE task: slow advertising (low power) or the normal 100 ms. Applied
 *        while no central is connected, by TI's rule for set parameters
 *        (gap_advertiser.h: disable, GapAdv_setParam, enable); advertising is
 *        always enabled again even if a parameter is refused (retried later).
 */
void BmsAdv_SetSlow(bool slow);

#ifdef __cplusplus
}
#endif

#endif /* BMS_ADVERTISE_H */
