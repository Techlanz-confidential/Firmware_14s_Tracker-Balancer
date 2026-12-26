/**
 * @file  bms_fault_log.h
 * @brief Fault log: one 96-byte record per fault, with every cell, thermistor, and MATLAB
 *        charge cycle count as they were when it rose, and when it cleared (BLE task only).
 *
 * Storage: a ring of BMS_FAULT_LOG_DEPTH (210) slots in its own ten flash pages
 * (bms_flash.h), 21 records per page. The oldest page is erased only when the ring
 * comes round, so at least BMS_FAULT_LOG_MIN_KEPT (189) records are always kept.
 *
 * One record per fault: it is written when the fault rises, with its last bytes (the clear
 * time) left blank. They are programmed when every fault in the record has cleared; that needs
 * no erase. A fault that is already in an open record is not logged again until it has cleared.
 *
 * Resets: a blank clear time shows after a reset which faults were active. One that is active
 * again within BMS_FAULT_LOG_STARTUP_DELAY_S of the AFE measuring is still the same fault: no
 * second record, and its clear time goes into the first. The others ended unseen: they are closed
 * with clear time 0 ("clear not recorded"), so the next fault of that kind gets its own record.
 *
 * Steps (BmsFaultLog_StepWithClear, every scheduler tick):
 *   STARTUP    first 60 s after boot: a fault that comes and goes is ignored (bench/debugger
 *              transients); one that is still there at 60 s is logged, with the
 *              readings and time of when it rose. Protection is active independently.
 *   IDLE       nothing waits. A fault edge captures the snapshot (cells, NTCs, current, AFE
 *              status) into RAM -> WAIT_CLOCK.
 *   WAIT_CLOCK the board clock is not set yet: nothing is written without a real time.
 *              Lost on reset before the clock is set.
 *   WAIT_SLOT  the clock is set: the record is written, stamped with the time the fault rose
 *              (clock minus time since capture), once a write token is free, writes are 1 s
 *              apart and no BLE read-out is in progress, also while connected. -> IDLE when
 *              written and verified; stays here after a failed write.
 * Eight snapshots can wait, each fault with its own readings and time. Only when all are taken
 * does a further fault merge into the newest (newFaults ORed, merged++).
 *
 * Flash wear: a token bucket allows BMS_FAULT_LOG_BURST records, then one per
 * BMS_FAULT_LOG_REFILL_S; a page is erased once per 21 records.
 *
 * Upgrade: records of firmware up to 0.6.31 (48-byte, NVOCMP) are copied once into
 * the ring, oldest first, as format-1 records (the old record verbatim), so they
 * stay readable. They are left in NVOCMP untouched.
 */
#ifndef BMS_FAULT_LOG_H
#define BMS_FAULT_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "2_AFE_Layer/bq76952_sm.h"
#include "6_SOC_Indicator/bms_features.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief Ring slots (10 pages x 21 records). Ages 0 .. DEPTH - 1. */
#define BMS_FAULT_LOG_DEPTH           (210u)

/** @brief Records always kept after the oldest page is erased (9 pages x 21). */
#define BMS_FAULT_LOG_MIN_KEPT        (189u)

/** @brief Record format: the 48-byte record of firmware up to 0.6.31, verbatim. */
#define BMS_FAULT_LOG_FORMAT_V1       (1u)

/** @brief Record format: full snapshot, fault occurred (this firmware). */
#define BMS_FAULT_LOG_FORMAT_FULL     (2u)

/** @brief Record format: a cleared fault as a record of its own (firmware up to 0.6.47; only read). */
#define BMS_FAULT_LOG_FORMAT_CLEARED  (3u)

/** @brief Record format in flash: as FULL, but crc covers bytes 0..83 and bytes 84..93 are the
 *         clear time with a CRC of their own (blank: not cleared). Read as FULL (BmsFaultLog_Read). */
#define BMS_FAULT_LOG_FORMAT_EVENT    (4u)

/** @brief Maximum accumulated write tokens in the wear-limiting bucket. */
#define BMS_FAULT_LOG_BURST           (20u)

/** @brief Initial write tokens available at boot (limits reset-loop flash wear). */
#define BMS_FAULT_LOG_BOOT_TOKENS     (20u)

/** @brief Token refill interval in seconds. */
#define BMS_FAULT_LOG_REFILL_S        (600u)

/** @brief Minimum spacing between consecutive fault-log writes in seconds. */
#define BMS_FAULT_LOG_SPACING_S       (1u)

/** @brief Startup fault-log suppression window in seconds (protection stays active). */
#define BMS_FAULT_LOG_STARTUP_DELAY_S (60u)

/** @brief Summary status bit: an old (NVOCMP) record could not be read at startup. */
#define BMS_FAULT_LOG_ST_READ_ERROR   (1u << 0)

/** @brief Summary status bit: the most recent erase, write or read-back failed. */
#define BMS_FAULT_LOG_ST_WRITE_ERROR  (1u << 1)

/** @brief Summary status bit: a fault is captured and waits for the board clock. */
#define BMS_FAULT_LOG_ST_WAIT_CLOCK   (1u << 2)

/** @brief cellMv value of a VC channel that is not a cell. */
#define BMS_FAULT_LOG_NO_CELL         (0xFFFFu)

/** @brief currentCa value when the current was not measured. */
#define BMS_FAULT_LOG_NO_CURRENT      (INT16_MIN)

/** @brief format bits 3..0 of a FORMAT_FULL record. */
#define BMS_FAULT_LOG_F_MEASURED      (1u << 0) /**< cells, stack, AFE fields valid  */
#define BMS_FAULT_LOG_F_REG2_SHIFT    (1u)      /**< bits 2..1: REG2 live state      */
#define BMS_FAULT_LOG_F_NTC           (1u << 3) /**< ntcDc valid                     */

/** @brief One fault-log record (96 bytes, little endian, no implicit padding, 6 x 16 on BLE). */
typedef struct
{
    uint32_t seq;           /**<  0 Sequence 1.., never 0 or 0xFFFFFFFF in a valid record. */
    uint32_t epoch;         /**<  4 Unix seconds when the fault rose (never 0 in FULL).   */
    uint32_t newFaults;     /**<  8 Fault bits that rose (merged batches ORed).            */
    uint32_t activeFaults;  /**< 12 AFE fault map at capture.                              */
    uint16_t cellMv[BMS_AFE_CHANNELS]; /**< 16 VC1..VC16 mV, BMS_FAULT_LOG_NO_CELL if no cell. */
    int16_t  ntcDc[6];      /**< 48 TS1, TS3, CFETOFF, DFETOFF, DCHG, DDSG, 0.1 degC.       */
    int16_t  currentCa;     /**< 60 Pack current, 10 mA (+ charging), NO_CURRENT unknown.  */
    uint16_t stack10mV;     /**< 62 Pack voltage, 10 mV.                                   */
    uint16_t batteryStatus; /**< 64 BQ76952 Battery Status.                                */
    uint16_t alarmStatus;   /**< 66 BQ76952 Alarm Status.                                  */
    int16_t  dieTempDc;     /**< 68 AFE die temperature, 0.1 degC.                         */
    uint8_t  safety[3];     /**< 70 Safety Status A, B, C.                                 */
    uint8_t  afeState;      /**< 73 BmsAfe_State.                                          */
    uint8_t  lastError;     /**< 74 BmsAfe_Error.                                          */
    uint8_t  periphFaults;  /**< 75 Peripheral fault byte (telemetry 0xAA[15]).            */
    uint8_t  merged;        /**< 76 Extra fault batches folded into this record.           */
    uint8_t  format;        /**< 77 bits 7..4 BMS_FAULT_LOG_FORMAT_*, 3..0 F_* flags.      */
    uint8_t  pad[2];        /**< 78 Alignment padding (0 in FULL/CLEARED, 0xFF in V1).     */
    uint32_t cycleCount;    /**< 80 MATLAB whole charge cycle count at capture.            */
    uint32_t clearEpoch;    /**< 84 Unix seconds when every fault in it had cleared, 0 not recorded. */
    uint16_t clearMaxMv;    /**< 88 Highest cell then, mV (0 unknown).                     */
    uint16_t clearMinMv;    /**< 90 Lowest cell then, mV (0 unknown).                      */
    uint16_t clearCrc;      /**< 92 In flash: CRC16-CCITT over bytes 84..91. Read as 0.    */
    uint16_t crc;           /**< 94 CRC16-CCITT over bytes 0..93.                          */
} BmsFaultLog_Record;

/** @brief Record of firmware up to 0.6.31 (48 bytes); a FORMAT_V1 record holds one
 *         verbatim in its first 48 bytes (bytes 48..76 and 78..93 are 0xFF). */
typedef struct
{
    uint32_t seq;
    uint32_t epoch;         /**< 0 if the clock was not set.                         */
    uint32_t uptimeS;
    uint32_t newFaults;
    uint32_t activeFaults;
    uint16_t batteryStatus;
    uint16_t alarmStatus;
    uint16_t minCellMv;
    uint16_t maxCellMv;
    uint16_t stack10mV;
    int16_t  dieTempDc;
    int16_t  minNtcDc;
    int16_t  maxNtcDc;
    uint8_t  safety[3];
    uint8_t  afeState;
    uint8_t  lastError;
    uint8_t  periphFaults;
    uint8_t  busRecoveries;
    uint8_t  merged;
    uint8_t  version;       /**< 1                                                   */
    uint8_t  flags;
    uint16_t crc;           /**< CRC16-CCITT over bytes 0..45.                       */
} BmsFaultLog_V1Record;

/** @brief BmsFaultLog_Step states. */
typedef enum
{
    BMS_FAULT_LOG_STARTUP    = 0,
    BMS_FAULT_LOG_IDLE       = 1,
    BMS_FAULT_LOG_WAIT_CLOCK = 2,
    BMS_FAULT_LOG_WAIT_SLOT  = 3
} BmsFaultLog_State;

/** @brief Fault-log counters and state. */
typedef struct
{
    uint32_t lastSeq;       /**< Newest stored record sequence (0 if empty).         */
    uint32_t pendingFaults; /**< Fault bits captured and not written yet.            */
    uint16_t writeFailures; /**< Saturating erase/write/verify failure count.        */
    uint16_t mergedTotal;   /**< Saturating count of merged fault batches.           */
    uint8_t  stored;        /**< Valid records in the ring (up to DEPTH).            */
    uint8_t  tokens;        /**< Write tokens currently available.                   */
    uint8_t  status;        /**< BMS_FAULT_LOG_ST_* bits.                            */
    uint8_t  state;         /**< BmsFaultLog_State.                                  */
} BmsFaultLog_Summary;

/**
 * @brief Boot: find the newest record, copy old NVOCMP records once, enter STARTUP.
 *
 * @param[in] u32NowS  Current uptime in seconds.
 */
void BmsFaultLog_Init(uint32_t u32NowS);

/**
 * @brief Advance the state machine (scheduler tick).
 *
 * @param[in] u32Risen    Fault bits that rose since the last step (0 = none).
 * @param[in] pstReading  AFE snapshot for a capture (NULL: none valid yet; only
 *                        read when @p u32Risen is not 0).
 * @param[in] u64Epoch    Board clock, Unix seconds (0 = not set).
 * @param[in] u32NowS     Uptime in seconds.
 * @param[in] u8Periph    Peripheral fault byte.
 * @param[in] bMayWrite   false keeps flash untouched this step (BLE timing).
 */
void BmsFaultLog_Step(uint32_t u32Risen, const BmsAfe_Reading *pstReading, uint64_t u64Epoch, uint32_t u32NowS,
                      uint8_t u8Periph, bool bMayWrite);

/**
 * @brief Advance the state machine with both rising and clearing fault edges.
 */
void BmsFaultLog_StepWithClear(uint32_t u32Risen, uint32_t u32Cleared, const BmsAfe_Reading *pstReading,
                               uint64_t u64Epoch, uint32_t u32NowS, uint8_t u8Periph, bool bMayWrite,
                               uint32_t u32CycleCount);

/**
 * @brief A deliberate reset follows: write everything that waits, without the 1 s spacing.
 *        Nothing without the clock (no real time, no record) or during STARTUP.
 */
void BmsFaultLog_SaveNow(uint64_t u64Epoch, uint32_t u32NowS);

/**
 * @brief Record by age from newest (0 = newest).
 *
 * Ages count from the record that was the newest at the last age 0 or BmsFaultLog_ResetView(),
 * so a record written during a read-out moves nothing.
 *
 * An EVENT record is handed out as FULL (a RAM copy, valid until the next call, crc over bytes
 * 0..93), so a reader that knows nothing of the clear time still accepts it. Others are read in
 * place. Holds the ring (no erase or write) until BmsFaultLog_Release().
 *
 * @return The record, or NULL past the oldest.
 */
const BmsFaultLog_Record *BmsFaultLog_Read(uint8_t u8Age);

/**
 * @brief Release the hold after a BLE read-out completes or disconnects.
 */
void BmsFaultLog_Release(void);

/**
 * @brief Count ages from the newest record of now (log summary asked for, link ended).
 */
void BmsFaultLog_ResetView(void);

/**
 * @brief Copy counters and state without touching flash.
 */
void BmsFaultLog_GetSummary(BmsFaultLog_Summary *pstOut);

/**
 * @brief Return true if committing the next fault record requires erasing a flash sector.
 */
bool BmsFaultLog_NeedsErase(void);

#ifdef __cplusplus
}
#endif

#endif /* BMS_FAULT_LOG_H */
