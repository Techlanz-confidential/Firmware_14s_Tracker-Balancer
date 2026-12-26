/**
 * @file  bms_thresholds.h
 * @brief Protection thresholds: defaults, range checks and the NVM record.
 *
 * Two alternating records in TI's NV store (customer IDs +2 and +3).
 * The original V1 record at customer ID +0 is readable across upgrades. Load and save only from the BLE
 * application task: the NV API runs through ICall, which belongs to it.
 *
 * The AFE engine (bq76952_sm.c) turns supported fields into data-memory codes,
 * writes them inside CONFIG_UPDATE and reads them back before trusting them.
 */
#ifndef BMS_THRESHOLDS_H
#define BMS_THRESHOLDS_H

#include <stdbool.h>
#include <stdint.h>

#include "1_Init/bms_board.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** Bumped when BmsThresholds changes shape; older NVM records migrate, new fields at their defaults. */
#define BMS_THRESHOLDS_VERSION (5u)

/** BQ76952 cell inputs used on this board. */
#define BMS_THRESHOLDS_CELL_MAP BMS_BOARD_CELL_MAP

typedef struct
{
    uint16_t covTripMv;        /**< Cell overvoltage trip (BQ76952 COV).                        */
    uint16_t covClearMv;       /**< Cell overvoltage recovery.                                  */
    uint16_t cuvTripMv;        /**< Cell undervoltage trip (BQ76952 CUV).                       */
    uint16_t cuvClearMv;       /**< Cell undervoltage recovery.                                 */
    uint16_t covDelayMs;       /**< COV must hold this long (AFE: 3.3 ms steps, 10 ms min).     */
    uint16_t cuvDelayMs;       /**< CUV must hold this long.                                    */
    uint16_t fullChargeMv;     /**< A cell at this voltage counts as full.                      */
    int16_t otTripDc;          /**< Overtemperature trip, 0.1 degC.                             */
    int16_t otClearDc;         /**< Overtemperature recovery, 0.1 degC.                         */
    int16_t utTripDc;          /**< Undertemperature trip, 0.1 degC.                            */
    int16_t utClearDc;         /**< Undertemperature recovery, 0.1 degC.                        */
    uint16_t cellMap;          /**< BQ76952 Vcell Mode: one bit per used cell input.            */
    /* Overcurrent, used only with buildMode 2 (fields 12..17). Trips in 10 mA, 500..32700 = 5..327 A. */
    uint16_t occTrip10mA;      /**< Charge overcurrent.                                         */
    uint16_t occDelayMs;       /**< Its AFE delay, 3..419 ms.                                   */
    uint16_t ocd1Trip10mA;     /**< Discharge overcurrent.                                      */
    uint16_t ocd1DelayMs;      /**< Its AFE delay, 3..419 ms.                                   */
    uint16_t ocd2Trip10mA;     /**< Discharge overcurrent, fast (>= ocd1Trip10mA).              */
    uint16_t ocd2DelayMs;      /**< Its AFE delay (<= ocd1DelayMs).                             */
    uint16_t packOvTrip10mV;   /**< Firmware Pack OV trip, 10 mV units (5280 = 52.80 V).        */
    uint16_t packOvClear10mV;  /**< Firmware Pack OV recovery, 10 mV units (5220 = 52.20 V).    */
    uint16_t packUvTrip10mV;   /**< Firmware Pack UV trip, 10 mV units (3360 = 33.60 V).        */
    uint16_t packUvClear10mV;  /**< Firmware Pack UV recovery, 10 mV units (3600 = 36.00 V).    */
    uint16_t packOvDelayMs;    /**< Firmware Pack OV detection/recovery hold, ms (default 6700). */
    uint16_t packUvDelayMs;    /**< Firmware Pack UV detection/recovery hold, ms (default 6700). */
    uint16_t shutdownMv;       /**< The board switches itself off at this lowest cell; 0 = never. */
    uint16_t otDetectS;        /**< Over the OT trip this long: overtemperature, s.             */
    uint16_t otRecoveryS;      /**< At or under the OT recovery this long: cleared, s.          */
    uint16_t utDetectS;        /**< Under the UT trip this long: undertemperature, s.           */
    uint16_t utRecoveryS;      /**< At or over the UT recovery this long: cleared, s.           */
} BmsThresholds;

/** Where the thresholds in use came from. */
typedef enum
{
    BMS_THRESHOLDS_FROM_NONE = 0,            /**< Not loaded yet.                            */
    BMS_THRESHOLDS_FROM_NVM = 1,             /**< Valid record read from NVM.                */
    BMS_THRESHOLDS_FROM_DEFAULTS = 2,        /**< No valid record; defaults loaded in RAM.   */
    BMS_THRESHOLDS_FROM_DEFAULTS_UNSAVED = 3 /**< No valid record; legacy write failure.    */
} BmsThresholds_Source;

/**
 * @brief Before BmsThresholds_Load(): the one temperature delay of older firmware (config otDelayMs).
 *
 * A board that has no detect and recovery times of its own yet starts with it for all four.
 */
void BmsThresholds_SetOldTempDelay(uint16_t delayMs);

/** @brief The defaults (the earlier firmware's values). */
void BmsThresholds_Defaults(BmsThresholds *out);

/** @brief True if every value is inside its range and trips and recoveries are ordered. */
bool BmsThresholds_Valid(const BmsThresholds *t);

/**
 * @brief BLE task only: read the NVM record into @p out. A missing, damaged or
 *        out-of-range record selects RAM defaults without a flash write.
 */
BmsThresholds_Source BmsThresholds_Load(BmsThresholds *out);

/** @brief BLE task only: validate and write @p t to NVM. @return true if stored. */
bool BmsThresholds_Save(const BmsThresholds *t);

/** @brief CRC-16/CCITT-FALSE of the values, as sent in telemetry. */
uint16_t BmsThresholds_Crc(const BmsThresholds *t);

#ifdef __cplusplus
}
#endif

#endif /* BMS_THRESHOLDS_H */
