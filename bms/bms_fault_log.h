/**
 * @file  bms_fault_log.h
 * @brief Fault log in NV: one record per fault occurrence, BLE task only.
 *
 * Storage: BMS_FAULT_LOG_DEPTH customer NV items (osal_snv, NVOCMP), one
 * 48-byte record each, slot = sequence % depth. There is no header item: the
 * newest record is the valid one with the highest sequence, so a record is
 * one NV write (atomic in NVOCMP) and a power cut can lose at most the record
 * being written. Every record carries a CRC16 and its own sequence; a slot
 * that fails either check is ignored.
 *
 * Flash wear is bounded: a token bucket allows BMS_FAULT_LOG_BURST records,
 * then one per BMS_FAULT_LOG_REFILL_S, and records are at least
 * BMS_FAULT_LOG_SPACING_S apart. Faults that rise meanwhile are never dropped:
 * they are merged into the next record (newFaults is a mask, merged counts the
 * batches folded in). Worst case is about 150 records a day.
 *
 * Fault bits are the AFE fault map (bq76952_sm.c, production numbering) plus
 * BMS_AFE_EDGE_I2C_REOPEN, which only appears in this log.
 */
#ifndef BMS_FAULT_LOG_H
#define BMS_FAULT_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bq76952_sm.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BMS_FAULT_LOG_DEPTH       (32u)
#define BMS_FAULT_LOG_VERSION     (1u)
#define BMS_FAULT_LOG_BURST       (8u)
#define BMS_FAULT_LOG_BOOT_TOKENS (2u) /* a reset loop cannot spend the burst */
#define BMS_FAULT_LOG_REFILL_S    (600u)
#define BMS_FAULT_LOG_SPACING_S   (10u)

/* Summary status bits. */
#define BMS_FAULT_LOG_ST_READ_ERROR  (1u << 0) /**< A slot could not be read at start. */
#define BMS_FAULT_LOG_ST_WRITE_ERROR (1u << 1) /**< The last write failed or read back wrong. */

    /** One record, little endian, no padding (offsets asserted in the .c file). */
    typedef struct
    {
        uint32_t seq;           /**<  0 1.., never 0 in a valid record.            */
        uint32_t epoch;         /**<  4 Unix seconds, 0 if the clock was unsynced. */
        uint32_t uptimeS;       /**<  8 seconds since start.                       */
        uint32_t newFaults;     /**< 12 fault bits that rose (merged batches ORed). */
        uint32_t activeFaults;  /**< 16 AFE fault map at capture.                  */
        uint16_t batteryStatus; /**< 20 */
        uint16_t alarmStatus;   /**< 22 */
        uint16_t minCellMv;     /**< 24 used cells only, 0 if no reading.          */
        uint16_t maxCellMv;     /**< 26 */
        uint16_t stack10mV;     /**< 28 */
        int16_t dieTempDc;      /**< 30 */
        int16_t minNtcDc;       /**< 32 measured pins only (0 if none).            */
        int16_t maxNtcDc;       /**< 34 */
        uint8_t safety[3];      /**< 36 Safety Status A, B, C.                     */
        uint8_t afeState;       /**< 39 BmsAfe_State.                              */
        uint8_t lastError;      /**< 40 BmsAfe_Error.                              */
        uint8_t periphFaults;   /**< 41 peripheral fault byte (telemetry 0xAA[15]). */
        uint8_t busRecoveries;  /**< 42 */
        uint8_t merged;         /**< 43 batches folded in beyond the first (sat.).  */
        uint8_t version;        /**< 44 BMS_FAULT_LOG_VERSION.                     */
        uint8_t flags;          /**< 45 bit0 measurements present, bits 2..1 REG2 live. */
        uint16_t crc;           /**< 46 CRC16-CCITT of bytes 0..45.                */
    } BmsFaultLog_Record;

    typedef struct
    {
        uint32_t lastSeq;       /**< Records written ever (newest sequence).    */
        uint32_t pendingFaults; /**< Waiting for the next allowed write.        */
        uint16_t writeFailures; /**< Saturating.                                */
        uint16_t mergedTotal;   /**< Batches merged since start (saturating).   */
        uint8_t stored;         /**< Valid records in NV (at most the depth).   */
        uint8_t tokens;         /**< Writes allowed right now.                  */
        uint8_t status;         /**< BMS_FAULT_LOG_ST_* bits.                   */
    } BmsFaultLog_Summary;

    /** @brief BLE task, once: find the newest record. @p nowS uptime seconds. */
    void BmsFaultLog_Init(uint32_t nowS);

    /** @brief BLE task: fault bits that rose since the last call (0 = none). */
    void BmsFaultLog_Note(uint32_t risen);

    /** @brief BLE task: true when a record is waiting and allowed to be written now. */
    bool BmsFaultLog_Due(uint32_t nowS);

    /**
 * @brief BLE task: write the waiting record. @p reading may be NULL (no
 *        measurement yet); its fields are then zero. On failure the faults
 *        stay waiting and the next attempt needs another token.
 * @return true when written and read back intact.
 */
    bool BmsFaultLog_Write(const BmsAfe_Reading *reading, uint64_t epoch, uint32_t nowS, uint8_t periphFaults);

    /**
 * @brief BLE task: the record @p age places back from the newest (0 newest).
 *        The returned buffer stays valid, and writes wait, until
 *        BmsFaultLog_Release. @return NULL if missing or damaged.
 */
    const BmsFaultLog_Record *BmsFaultLog_Read(uint8_t age);
    void BmsFaultLog_Release(void);

    void BmsFaultLog_GetSummary(BmsFaultLog_Summary *out);

#ifdef __cplusplus
}
#endif

#endif /* BMS_FAULT_LOG_H */
