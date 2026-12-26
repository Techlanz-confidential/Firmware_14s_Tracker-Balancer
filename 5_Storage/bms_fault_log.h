/**
 * @file  bms_fault_log.h
 * @brief Fault log: one 48-byte record for each BMS fault, with only the readings that belong to
 *        it: cell voltages, current, thermistors or AFE temperature (BLE task only).
 *
 * Storage: a ring of BMS_FAULT_LOG_DEPTH (420) slots in its own ten flash pages
 * (bms_flash.h), 42 records per page. The oldest page is erased only when the ring
 * comes round, so at least BMS_FAULT_LOG_MIN_KEPT (378) records are always kept.
 *
 * One record per fault: it is written when the fault rises, with its clear time left blank. That
 * is programmed when the fault has cleared; it needs no erase. A fault that is already in an open
 * record is not logged again until it has cleared. Faults that rise together get a record each.
 *
 * Resets: a blank clear time shows after a reset which faults were active. One that is active
 * again within BMS_FAULT_LOG_STARTUP_DELAY_S of the AFE measuring is still the same fault: no
 * second record, and its clear time goes into the first. The others ended unseen: they are closed
 * with clear time 0 ("clear not recorded"), so the next fault of that kind gets its own record.
 *
 * Steps (BmsFaultLog_Step, every scheduler tick):
 *   STARTUP    first 60 s after boot: a fault that comes and goes is ignored (bench/debugger
 *              transients); one that is still there at 60 s is logged, with the
 *              readings and time of when it rose. Protection is active independently.
 *   IDLE       nothing waits. A fault captures its snapshot into RAM -> WAIT_CLOCK.
 *   WAIT_CLOCK the board clock is not set yet: nothing is written without a real time.
 *              Lost on reset before the clock is set.
 *   WAIT_SLOT  the clock is set: the record is written, stamped with the time the fault rose
 *              (clock minus time since capture), once a write token is free, writes are 1 s
 *              apart and no BLE read-out is in progress, also while connected. -> IDLE when
 *              written and verified; stays here after a failed write.
 * Fourteen faults can wait, each with its own readings and time; further ones are counted only.
 *
 * Flash wear: a token bucket allows BMS_FAULT_LOG_BURST records, then one per
 * BMS_FAULT_LOG_REFILL_S; a page is erased once per 42 records.
 */
#ifndef BMS_FAULT_LOG_H
#define BMS_FAULT_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "2_AFE_Layer/bms_faults.h"
#include "2_AFE_Layer/bq76952_sm.h"
#include "6_SOC_Indicator/bms_features.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief Ring slots (10 pages x 42 records). Ages 0 .. DEPTH - 1. */
#define BMS_FAULT_LOG_DEPTH           (420u)

/** @brief Records always kept after the oldest page is erased (9 pages x 42). */
#define BMS_FAULT_LOG_MIN_KEPT        (378u)

/** @brief Record format (info bits 7..4). 1..4 were the 96-byte records of firmware up to 0.6.55. */
#define BMS_FAULT_LOG_FORMAT          (5u)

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

/** @brief Summary status bit: the most recent erase, write or read-back failed. */
#define BMS_FAULT_LOG_ST_WRITE_ERROR  (1u << 1)

/** @brief Summary status bit: a fault is captured and waits for the board clock. */
#define BMS_FAULT_LOG_ST_WAIT_CLOCK   (1u << 2)

/** @brief Cells in a voltage snapshot. */
#define BMS_FAULT_LOG_CELLS           (14u)

/** @brief cellMv of a cell the pack does not have (or: not measured). An open cell reads 0. */
#define BMS_FAULT_LOG_NO_CELL         (0xFFFFu)

/** @brief currentMa when the current was not measured. */
#define BMS_FAULT_LOG_NO_CURRENT      (INT32_MIN)

/** @brief ntcDc / afeDc when the temperature was not measured. */
#define BMS_FAULT_LOG_NO_TEMP         (INT16_MIN)

/** @brief Pack state when no reading was there. */
#define BMS_FAULT_LOG_NO_STATE        (15u)

/** @brief What the snapshot of a fault holds: only the readings that belong to it. */
typedef enum
{
    BMS_FAULT_SNAP_VOLTAGE = 0, /**< cellMv: cell and pack voltage faults, open cell wire */
    BMS_FAULT_SNAP_CURRENT = 1, /**< currentMa: overcurrent, current sensor               */
    BMS_FAULT_SNAP_TEMP    = 2, /**< ntcDc: overtemperature, undertemperature             */
    BMS_FAULT_SNAP_AFE     = 3  /**< afeDc: AFE chip overtemperature                      */
} BmsFaultLog_Snap;

/** @brief One fault: 48 bytes, little endian, no padding, 3 x 16 on BLE. */
typedef struct
{
    uint32_t seq;           /**<  0 Sequence 1.., never 0 or 0xFFFFFFFF in a valid record.  */
    uint32_t epoch;         /**<  4 Unix seconds when the fault rose.                       */
    uint16_t cycle;         /**<  8 Whole charge cycles then.                               */
    uint8_t  fault;         /**< 10 Which fault: its bit number in bms_faults.h.            */
    uint8_t  info;          /**< 11 bits 7..4 BMS_FAULT_LOG_FORMAT, 3..0 pack state then.   */
    union
    {
        uint16_t cellMv[BMS_FAULT_LOG_CELLS]; /**< Cell 1.., mV, BMS_FAULT_LOG_NO_CELL.     */
        int32_t  currentMa;                   /**< + charging, BMS_FAULT_LOG_NO_CURRENT.    */
        int16_t  ntcDc[BMS_AFE_NTC_COUNT];    /**< NTC1..NTC6, 0.1 degC (open <= -450).     */
        int16_t  afeDc;                       /**< AFE chip, 0.1 degC.                      */
    } snap;                 /**< 12 By BmsFaultLog_SnapOf(fault); the rest of the 28 bytes is 0. */
    uint32_t clearEpoch;    /**< 40 Unix seconds when it had cleared, 0 not recorded.       */
    uint16_t clearCrc;      /**< 44 In flash: CRC16-CCITT over bytes 40..43. Read as 0.     */
    uint16_t crc;           /**< 46 In flash over bytes 0..39 (the clear time comes later).
                             *      Read as CRC16-CCITT over bytes 0..45.                    */
} BmsFaultLog_Record;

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
    uint16_t lostTotal;     /**< Faults lost: more than the RAM queue holds.         */
    uint16_t stored;        /**< Valid records in the ring (up to DEPTH).            */
    uint8_t  tokens;        /**< Write tokens currently available.                   */
    uint8_t  status;        /**< BMS_FAULT_LOG_ST_* bits.                            */
    uint8_t  state;         /**< BmsFaultLog_State.                                  */
} BmsFaultLog_Summary;

/**
 * @brief Boot: find the newest record, enter STARTUP. Records of older firmware are not read: their
 *        pages are erased as the ring reaches them, and the sequence numbers go on from theirs.
 *
 * @param[in] u32NowS  Current uptime in seconds.
 */
void BmsFaultLog_Init(uint32_t u32NowS);

/**
 * @brief Advance the state machine (scheduler tick).
 *
 * @param[in] u32Risen       Fault map bits that rose since the last step. Those outside
 *                           BMS_FAULT_MASK_LOG are ignored. Each one gets a record of its own.
 * @param[in] u32Cleared     Bits that cleared.
 * @param[in] pstReading     The reading that showed them (NULL: none valid yet).
 * @param[in] u64Epoch       Board clock, Unix seconds (0 = not set).
 * @param[in] u32NowS        Uptime in seconds.
 * @param[in] bMayWrite      false keeps flash untouched this step.
 * @param[in] u32CycleCount  Whole charge cycles now.
 */
void BmsFaultLog_Step(uint32_t u32Risen, uint32_t u32Cleared, const BmsAfe_Reading *pstReading, uint64_t u64Epoch,
                      uint32_t u32NowS, bool bMayWrite, uint32_t u32CycleCount);

/** @brief Which readings a record of fault bit @p u8Fault holds. */
BmsFaultLog_Snap BmsFaultLog_SnapOf(uint8_t u8Fault);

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
 * Handed out as a RAM copy, valid until the next call, with its crc over bytes 0..45. Holds the ring (no erase or write) until BmsFaultLog_Release().
 *
 * @return The record, or NULL past the oldest.
 */
const BmsFaultLog_Record *BmsFaultLog_Read(uint16_t u16Age);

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
