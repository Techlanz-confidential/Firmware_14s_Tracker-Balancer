/**
 * @file  bms_fault_log.h
 * @brief Fault log in NV: one record per fault occurrence, BLE task only.
 *
 * Storage: 100 CRC-protected 48-byte records in NVOCMP application subitems.
 * Existing 32- and 44-slot BLE customer records remain readable by sequence.
 *
 * Startup suppression: fault edges during the first BMS_FAULT_LOG_STARTUP_DELAY_S
 * (60 s) after boot are ignored so debugger/bench connection transients are not
 * recorded. Hardware and DIO23 charge protection remain active independently.
 *
 * Flash wear is bounded: a token bucket allows BMS_FAULT_LOG_BURST records,
 * then one per BMS_FAULT_LOG_REFILL_S, and records are at least
 * BMS_FAULT_LOG_SPACING_S apart. Faults that rise after startup meanwhile are
 * merged into the next record (newFaults is a mask, merged counts folded batches).
 */
#ifndef BMS_FAULT_LOG_H
#define BMS_FAULT_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "2_AFE_Layer/bq76952_sm.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief Number of persistent fault-log ring slots in NVOCMP. */
#define BMS_FAULT_LOG_DEPTH           (100u)

/** @brief Legacy ring depth up to firmware 0.6.1 (slot = seq % 32). */
#define BMS_FAULT_LOG_LEGACY_DEPTH    (32u)

/** @brief Fault-log record format version. */
#define BMS_FAULT_LOG_VERSION         (1u)

/** @brief Maximum accumulated write tokens in the wear-limiting bucket. */
#define BMS_FAULT_LOG_BURST           (8u)

/** @brief Initial write tokens available at boot (limits reset-loop flash wear). */
#define BMS_FAULT_LOG_BOOT_TOKENS     (2u)

/** @brief Token refill interval in seconds. */
#define BMS_FAULT_LOG_REFILL_S        (600u)

/** @brief Minimum spacing between consecutive NVM fault-log writes in seconds. */
#define BMS_FAULT_LOG_SPACING_S       (10u)

/** @brief Startup fault-log suppression window in seconds (protection stays active). */
#define BMS_FAULT_LOG_STARTUP_DELAY_S (60u)

/** @brief Summary status bit: at least one slot failed to read at startup. */
#define BMS_FAULT_LOG_ST_READ_ERROR   (1u << 0)

/** @brief Summary status bit: the most recent NVM write or read-back failed. */
#define BMS_FAULT_LOG_ST_WRITE_ERROR  (1u << 1)

/** @brief One persistent fault-log record (48 bytes, little endian, no padding). */
typedef struct
{
    uint32_t seq;           /**<  0 Monotonic sequence 1.., never 0 in valid record. */
    uint32_t epoch;         /**<  4 Unix seconds, 0 if clock unsynchronized.        */
    uint32_t uptimeS;       /**<  8 Seconds since boot.                             */
    uint32_t newFaults;     /**< 12 Fault bits that rose (merged batches ORed).     */
    uint32_t activeFaults;  /**< 16 AFE fault map at capture.                       */
    uint16_t batteryStatus; /**< 20 BQ76952 Battery Status word.                    */
    uint16_t alarmStatus;   /**< 22 BQ76952 Alarm Status word.                      */
    uint16_t minCellMv;     /**< 24 Lowest populated cell mV (0 if unmeasured).     */
    uint16_t maxCellMv;     /**< 26 Highest populated cell mV.                      */
    uint16_t stack10mV;     /**< 28 Stack voltage in 10 mV units.                   */
    int16_t  dieTempDc;     /**< 30 AFE internal die temperature in 0.1 degC.       */
    int16_t  minNtcDc;      /**< 32 Coldest measured thermistor in 0.1 degC.        */
    int16_t  maxNtcDc;      /**< 34 Hottest measured thermistor in 0.1 degC.        */
    uint8_t  safety[3];     /**< 36 Safety Status A, B, C.                          */
    uint8_t  afeState;      /**< 39 BmsAfe_State.                                   */
    uint8_t  lastError;     /**< 40 BmsAfe_Error.                                   */
    uint8_t  periphFaults;  /**< 41 Peripheral fault byte (telemetry 0xAA[15]).     */
    uint8_t  busRecoveries; /**< 42 I2C driver reopen count.                        */
    uint8_t  merged;        /**< 43 Extra fault batches folded into this record.    */
    uint8_t  version;       /**< 44 BMS_FAULT_LOG_VERSION.                          */
    uint8_t  flags;         /**< 45 bit0 measured, bits 2..1 REG2 live state.       */
    uint16_t crc;           /**< 46 CRC16-CCITT over bytes 0..45.                   */
} BmsFaultLog_Record;

/** @brief Fault-log runtime counters and wear-bucket status. */
typedef struct
{
    uint32_t lastSeq;       /**< Newest persisted record sequence (0 if empty).     */
    uint32_t pendingFaults; /**< Fault bits waiting for the next allowed NV write.  */
    uint16_t writeFailures; /**< Saturating NV write/verify failure count.          */
    uint16_t mergedTotal;   /**< Saturating count of merged fault batches.          */
    uint8_t  stored;        /**< Valid records present in NV (up to DEPTH).         */
    uint8_t  tokens;        /**< Write tokens currently available.                  */
    uint8_t  status;        /**< BMS_FAULT_LOG_ST_* status bitmask.                 */
} BmsFaultLog_Summary;

/**
 * @brief Initialize the fault log at boot and arm the 60 s startup suppression window.
 *
 * @param[in] u32NowS  Current uptime in seconds.
 */
void BmsFaultLog_Init(uint32_t u32NowS);

/**
 * @brief Record newly risen fault edges unless still inside the 60 s startup window.
 *
 * @param[in] u32RisenFaults  Bitmask of newly risen fault edges (0 = none).
 * @param[in] u32NowS         Current uptime in seconds.
 */
void BmsFaultLog_Note(uint32_t u32RisenFaults, uint32_t u32NowS);

/**
 * @brief Check whether a pending fault record may be written to NVM at @p u32NowS.
 *
 * @param[in] u32NowS  Current uptime in seconds.
 *
 * @return true when startup suppression has elapsed, faults are pending, read buffer
 *         is unheld, a write token is available, and spacing has elapsed.
 */
bool BmsFaultLog_Due(uint32_t u32NowS);

/**
 * @brief Write the pending fault-log record to NVM and verify by read-back.
 *
 * @param[in] pstReading     Latest AFE snapshot (NULL if no valid sample exists yet).
 * @param[in] u64Epoch       Current Unix epoch seconds (0 if unsynchronized).
 * @param[in] u32NowS        Current uptime in seconds.
 * @param[in] u8PeriphFaults Peripheral fault flags byte.
 *
 * @return true when written and verified intact; false otherwise.
 */
bool BmsFaultLog_Write(const BmsAfe_Reading *pstReading, uint64_t u64Epoch, uint32_t u32NowS, uint8_t u8PeriphFaults);

/**
 * @brief Read a persisted fault record by age from newest (0 = newest).
 *
 * Holds the shared record buffer against writes until BmsFaultLog_Release().
 *
 * @param[in] u8Age  Record age index (0 .. BMS_FAULT_LOG_DEPTH - 1).
 *
 * @return Pointer to the read record, or NULL if missing/corrupt/out of range.
 */
const BmsFaultLog_Record *BmsFaultLog_Read(uint8_t u8Age);

/**
 * @brief Release the shared read buffer after BLE readout completes or disconnects.
 */
void BmsFaultLog_Release(void);

/**
 * @brief Copy current fault-log counters and token state without reading flash.
 *
 * @param[out] pstOut  Destination summary structure.
 */
void BmsFaultLog_GetSummary(BmsFaultLog_Summary *pstOut);

#ifdef __cplusplus
}
#endif

#endif /* BMS_FAULT_LOG_H */
