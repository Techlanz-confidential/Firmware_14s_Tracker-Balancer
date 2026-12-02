/**
 * @file  bq76952_sm.h
 * @brief Non-blocking BQ76952 engine: one I2C transaction at a time, stepped
 *        from one software interrupt (bms_core.c), never waiting in a loop.
 *
 * Contexts:
 *  - BmsAfe_Step(): the BMS software interrupt only (bms_core.c).
 *  - BmsAfe_I2cCallback(): TI I2C driver callback (its SWI); records and wakes.
 *  - BmsAfe_Open()/BmsAfe_Recover()/BmsAfe_RequestConfig(): BLE task only.
 *
 * Never sent: the AFE RESET subcommand, FET commands, REG0/REG1/REG2 changes.
 * On the tracker PCB the MCU runs from REG1, so any of those could cut its
 * own supply. Auto-shutdown is written off for the same reason.
 */
#ifndef BQ76952_SM_H
#define BQ76952_SM_H

#include <stdbool.h>
#include <stdint.h>

#include <ti/drivers/I2C.h>

#include "bms_thresholds.h"
#include "bms_models.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BMS_AFE_CHANNELS (16u)

/** Engine state, sent in telemetry. */
typedef enum
{
    BMS_AFE_ST_IDLE = 0,    /**< Not opened.                                       */
    BMS_AFE_ST_PROBE = 1,   /**< Reading the device number.                        */
    BMS_AFE_ST_CONFIG = 2,  /**< Writing thresholds inside CONFIG_UPDATE.           */
    BMS_AFE_ST_VERIFY = 3,  /**< Reading the written settings back.                 */
    BMS_AFE_ST_RUN = 4,     /**< Measuring every 100 ms.                            */
    BMS_AFE_ST_RECOVER = 5, /**< Waiting for the BLE task to reopen the I2C driver. */
    BMS_AFE_ST_BACKOFF = 6, /**< A failed step: retrying after a pause.             */
    BMS_AFE_ST_WAKE = 7      /**< Volatile SLEEP_DISABLE command after initialization. */
} BmsAfe_State;

/** Last error, sent in telemetry. */
typedef enum
{
    BMS_AFE_ERR_NONE = 0,
    BMS_AFE_ERR_NACK = 1,        /**< Address or data not acknowledged.             */
    BMS_AFE_ERR_TIMEOUT = 2,     /**< Transfer passed its deadline (cancelled).     */
    BMS_AFE_ERR_BUS = 3,         /**< Bus busy, arbitration lost or driver refused. */
    BMS_AFE_ERR_DEVICE_ID = 4,   /**< Device number is not 0x7695.                  */
    BMS_AFE_ERR_ECHO = 5,        /**< Subcommand never echoed back.                 */
    BMS_AFE_ERR_CHECKSUM = 6,    /**< Subcommand response checksum wrong.           */
    BMS_AFE_ERR_CFG_MODE = 7,    /**< CONFIG_UPDATE never entered or left.          */
    BMS_AFE_ERR_VERIFY = 8,      /**< A written setting read back different.        */
    BMS_AFE_ERR_SEALED = 9,      /**< Device sealed: settings cannot be written.    */
    BMS_AFE_ERR_DRIVER = 10      /**< I2C driver would not open.                    */
} BmsAfe_Error;

/** Config result bits, sent in telemetry. */
#define BMS_AFE_CFG_APPLIED  (1u << 0) /**< Written inside CONFIG_UPDATE.           */
#define BMS_AFE_CFG_VERIFIED (1u << 1) /**< Every byte read back as written.        */

/** One finished measurement cycle (published by bms_core.c). */
typedef struct
{
    uint16_t cellMap;
    BmsModel_Result model; /* populated by the core on publication */
    int16_t channelMv[BMS_AFE_CHANNELS]; /**< VC1..VC16, mV (raw, signed).           */
    uint16_t batteryStatus;              /**< Battery Status (0x12).                 */
    uint16_t alarmStatus;                /**< Alarm Status (0x62).                   */
    uint32_t stackMv;                    /**< Stack voltage, mV.                     */
    uint8_t safety[6];                   /**< Safety Alert/Status A, B, C (0x02..07). */
    int16_t ntcDc[6]; /* TS1, TS2, TS3, CFETOFF, DFETOFF, DCHG */
    bool ntcMeasured;
    int16_t dieTempDc;                   /**< Internal temperature, 0.1 degC.        */
    uint32_t activeAfeFaults;
    uint32_t latchedAfeFaults;
    uint32_t faultSampleCycle;
    uint32_t cycles;                     /**< Completed measurement cycles.          */
    uint32_t readsFailed;                /**< Failed transactions since boot.        */
    uint16_t deviceNumber;               /**< From PROBE (0x7695).                   */
    uint16_t appliedCrc;                 /**< Thresholds CRC last applied.           */
    uint8_t busRecoveries;               /**< Driver reopens (saturating).           */
    uint8_t configFlags;                 /**< BMS_AFE_CFG_* bits.                    */
    uint8_t state;                       /**< BmsAfe_State.                          */
    uint8_t lastError;                   /**< BmsAfe_Error.                          */
} BmsAfe_Reading;

/**
 * @brief BLE task, once, before the BMS timer starts: open the I2C driver in
 *        callback mode and stage the thresholds to apply.
 * @return false if the driver will not open (the engine retries via Recover).
 */
bool BmsAfe_Open(uint_least8_t i2cIndex, const BmsThresholds *thresholds);

/**
 * @brief BMS software interrupt: advance by as much as possible without waiting.
 * @param tick 10 ms ticks since start.
 * @return true when a measurement cycle has just completed (read BmsAfe_Latest).
 */
bool BmsAfe_Step(uint32_t tick);

/** @brief The reading as of the last completed cycle (SWI or core sequence-checked reader). */
const BmsAfe_Reading *BmsAfe_Latest(void);

/** @brief BLE task: true while the engine waits for the I2C driver to be reopened. */
bool BmsAfe_NeedsRecovery(void);
uint8_t BmsAfe_FaultBits(void);

/** @brief BLE task: close the I2C driver, free a held bus, reopen. */
void BmsAfe_Recover(void);

/** @brief BLE task: new thresholds; applied and verified at the next opportunity. */
void BmsAfe_RequestConfig(const BmsThresholds *thresholds);

/** @brief Set by bms_core.c: posts the BMS software interrupt. */
void BmsAfe_SetWakeFn(void (*wakeFn)(void));

#ifdef __cplusplus
}
#endif

#endif /* BQ76952_SM_H */
