/**
 * @file  bms_usage.c
 * @brief Usage counter (seconds powered) and cycle count with a 2 min NV checkpoint, and the
 *        RAM Unix clock set by the phone (command 0x13). BLE task only.
 *
 * Time base: the RTC's 48-bit counter in 8 us units (RTCGet48BitTime8Us),
 * which keeps running in standby, so whole seconds are counted exactly
 * whatever the BLE task's timer period is.
 *
 *   BmsUsage_Update() (BLE task, every second)
 *        |
 *   elapsed = RTC now - RTC last time      in 8 us ticks; whole seconds are taken, the rest is kept
 *        |
 *   powered time += elapsed, Unix clock += elapsed (if the app has set it)
 *        |
 *   a new cycle, 2 min over, or BmsUsage_SaveSoon()?
 *        | yes                                | no: done
 *   BmsUsage_Checkpoint(): seconds, cycles, cycle progress and SOC with a CRC to NV, read back
 */
#include "bms_usage.h"
#include <string.h>
#include "bms_crc.h"             /* CRC16 of the NV record           */
#include <stdbool.h>             /* bool                             */
#include "bms_nv_layout.h"       /* NV item id BMS_NV_USAGE       */
#include <ti/common/nv/nvintf.h> /* NVINTF_NOTFOUND          */

#define USAGE_ID           BMS_NV_USAGE      /* customer NV item for the checkpoint            */
#define RTC_MASK           0xFFFFFFFFFFFFULL /* the RTC counter is 48 bits: wrap-safe deltas  */
#define CYCLE_STEPS        200u              /* SOC % steps in one cycle (100 out + 100 in)   */
#define STEP_PARTS         100u              /* the progress is kept in 1/100 of a step       */
#define TICKS_PER_SECOND   125000u           /* 8 us RTC units per second                     */
/* A power cut gives no warning, so this is the most usage it can lose. 24 bytes each: about
 * 700 erases a year for each of the 6 NV pages when powered all the time. */
#define CHECKPOINT_SECONDS 120u
#define SAVE_SOON_MIN_S    10u /* a link that drops again and again cannot wear the flash */

/* NV record: 8 bytes (4 seconds + 2 version + 2 CRC), no padding (asserted). */
typedef struct
{
    uint32_t seconds; /* usage seconds at the checkpoint             */
    uint16_t version; /* record format, 1                            */
    uint16_t crc;     /* CRC16 over the 6 bytes before it            */
} UsageRecord;

_Static_assert(sizeof(UsageRecord) == 8u && offsetof(UsageRecord, crc) == 6u, "usage record v1");
_Static_assert(USAGE_ID <= BLE_NVID_CUST_END, "usage NV ID outside customer range");

/* V2 shares the V1 prefix and NV item, preserving the existing fault-log slots. */
typedef struct
{
    UsageRecord usage; /* its crc field holds the 1/100 steps of the progress; 0 in older records */
    uint32_t cycles;
    uint8_t progress; /* towards the next cycle, SOC % steps; 0 in older records */
    uint8_t soc;      /* displayed SOC + 1; 0: none (older records)              */
    uint16_t crc;
} UsageRecordV2;
_Static_assert(sizeof(UsageRecordV2) == 16u && offsetof(UsageRecordV2, crc) == 14u, "usage record v2");

static uint32_t savedCycles;
static uint16_t savedProgress;
static uint8_t  savedSoc = BMS_USAGE_NO_SOC;
static uint8_t  liveSoc = BMS_USAGE_NO_SOC;
static uint32_t resetModelCount; /* subtract the pre-reset whole cycles for the rest of this boot */
static uint64_t anchor;              /* RTC value of the last whole second counted                    */
static uint64_t unixSeconds;         /* zero until host sync; independent of saved usage */
static uint32_t seconds;             /* usage seconds (saturates at UINT32_MAX, ~136 years)            */
static uint16_t secondsToCheckpoint; /* seconds left until the next NV write                   */
static uint8_t status;               /* 0 OK, 1 stored record unreadable, 2 last write failed          */

/**
 * @brief Restore persisted usage uptime and cycle count from NVOCMP item BMS_NV_USAGE at boot.
 *
 * @param[in] now  Initial 48-bit RTC hardware timestamp in 8-us ticks (from app_main.c).
 */
void BmsUsage_Start(uint64_t now)
{
    UsageRecord record;
    /* Probe first 8 bytes (common V1/V2/V3 prefix) from customer NV item BMS_NV_USAGE. */
    uint8_t rc = osal_snv_read(USAGE_ID, sizeof(record), &record); /* 8 bytes */
    anchor = now;                                                  /* count from here           */
    unixSeconds = 0;                                               /* clock unsynced after reset */
    seconds = 0;
    resetModelCount = 0u;
    savedCycles = 1u; /* V003 starts its counter at one. */
    savedProgress = 0u;
    savedSoc = BMS_USAGE_NO_SOC;
    liveSoc = BMS_USAGE_NO_SOC;
    /* Allow overwriting only if NV item is empty (fresh board) or validates cleanly below. */
    bool writable = rc == NVINTF_NOTFOUND; /* a blank store may be written */

    /* Accept V1 (8-byte uptime only) record if version == 1 and CRC16 matches bytes 0..5. */
    if (rc == SUCCESS && record.version == 1u && record.crc == BmsCrc16(&record, offsetof(UsageRecord, crc)))
    {
        seconds = record.seconds; /* continue from the checkpoint */
        writable = true;
    }

    /* Accept V2/V3 (16-byte uptime + whole cycles) record after reading full UsageRecordV2 and checking CRC16. */
    if (rc == SUCCESS && (record.version == 2u || record.version == 3u))
    {
        UsageRecordV2 full;
        if (osal_snv_read(USAGE_ID, sizeof(full), &full) == SUCCESS &&
            full.usage.version == record.version && (full.cycles >= 1u || record.version == 3u) &&
            full.crc == BmsCrc16(&full, offsetof(UsageRecordV2, crc)))
        {
            seconds = full.usage.seconds;
            savedCycles = full.cycles;
            savedProgress = ((full.progress < CYCLE_STEPS) && (full.usage.crc < STEP_PARTS))
                                ? (uint16_t)((full.progress * STEP_PARTS) + full.usage.crc)
                                : 0u;
            savedSoc = ((full.soc >= 1u) && (full.soc <= 101u)) ? (uint8_t)(full.soc - 1u) : BMS_USAGE_NO_SOC;
            liveSoc = savedSoc;
            writable = true;
        }
    }
    /* Lock out writes (status = 1) if existing NV data is corrupt/unknown so evidence is preserved. */
    status = writable ? 0u : 1u; /* an unreadable record is never overwritten */
    secondsToCheckpoint = CHECKPOINT_SECONDS;
}

/**
 * @brief Return the whole cycle baseline loaded from NV at boot (or latest verified checkpoint).
 *
 * @return Saved whole cycle count used by BmsModels_RestoreCycles() and BmsUsage_Update().
 */
uint32_t BmsUsage_SavedCycles(void)
{
    return savedCycles;
}

uint16_t BmsUsage_SavedProgress(void)
{
    return savedProgress;
}

uint8_t BmsUsage_SavedSoc(void)
{
    return savedSoc;
}

void BmsUsage_NoteSoc(uint8_t soc)
{
    if (soc > 100u)
    {
        return; /* not known now: keep the last one */
    }

    liveSoc = soc;
    if ((savedSoc > 100u) || (soc != savedSoc))
    {
        BmsUsage_SaveSoon();
    }
}

void BmsUsage_SaveSoon(void)
{
    if ((CHECKPOINT_SECONDS - secondsToCheckpoint) >= SAVE_SOON_MIN_S)
    {
        secondsToCheckpoint = 0u;
    }
}

/**
 * @brief Serialize UsageRecordV2 with CRC16 into BMS_NV_USAGE and verify by immediate read-back.
 *
 * @param[in] cycles    Total whole cycle count to persist alongside seconds.
 * @param[in] progress  Progress towards the next one, 0..19999.
 */
static void BmsUsage_Checkpoint(uint32_t cycles, uint16_t progress)
{
    UsageRecordV2 record = {0}, check;
    record.usage.seconds = seconds;
    /* Use V3 tag when resetting cycles to 0 explicitly; otherwise V2. */
    record.usage.version = cycles == 0u ? 3u : 2u; /* V3 permits an explicit zero. */
    record.cycles = cycles;
    record.progress = (uint8_t)(progress / STEP_PARTS);
    record.usage.crc = progress % STEP_PARTS;
    record.soc = (liveSoc <= 100u) ? (uint8_t)(liveSoc + 1u) : 0u;
    record.crc = BmsCrc16(&record, offsetof(UsageRecordV2, crc));
    /* Restart the countdown before attempting flash write; mark status = 2 until verified. */
    secondsToCheckpoint = CHECKPOINT_SECONDS;
    status = 2u;
    if (osal_snv_write(USAGE_ID, sizeof(record), &record) == SUCCESS &&
        osal_snv_read(USAGE_ID, sizeof(check), &check) == SUCCESS &&
        memcmp(&record, &check, sizeof(record)) == 0)
    {
        savedCycles = cycles;
        savedProgress = progress;
        savedSoc = liveSoc;
        status = 0u;
    }
}

/**
 * @brief Translate MATLAB model cycle count relative to any in-session cycle reset baseline.
 *
 * @param[in] modelCount  Current V003 cumulative cycle count from BmsModels_TotalCycles().
 *
 * @return User-visible whole cycles since last maintenance reset.
 */
uint32_t BmsUsage_Cycles(uint32_t modelCount)
{
    return modelCount >= resetModelCount ? modelCount - resetModelCount : 0u;
}

/**
 * @brief Reset persisted whole cycle counter to zero (triggered by BLE command 0x1C + SW1 confirm).
 *
 * @param[in] modelCount  Current V003 cycle count subtracted as new baseline offset.
 *
 * @return true if checkpoint succeeded cleanly; false if NV store is locked or write failed.
 */
bool BmsUsage_ResetCycles(uint32_t modelCount)
{
    /* Refuse reset if boot detected an unreadable NV record (status == 1). */
    if (status == 1u) return false;
    BmsUsage_Checkpoint(0u, 0u);
    if (status != 0u) return false;
    resetModelCount = modelCount;
    return true;
}

/**
 * @brief Accumulate whole powered seconds from 48-bit RTC and checkpoint every 2 min or on a new cycle.
 *
 * @param[in] now         Current 48-bit RTC hardware value in 8-us ticks (from app_main.c).
 * @param[in] modelCount  Current cumulative cycles from BmsModels_TotalCycles().
 * @param[in] progress    BmsModels_CycleProgress().
 */
void BmsUsage_Update(uint64_t now, uint32_t modelCount, uint16_t progress)
{
    /* Compute elapsed whole seconds using 48-bit modular subtraction; preserve sub-second remainder. */
    uint64_t elapsed = ((now - anchor) & RTC_MASK) / TICKS_PER_SECOND; /* whole seconds, 48-bit wrap-safe */
    uint32_t cycles = BmsUsage_Cycles(modelCount);
    if (cycles < savedCycles) cycles = savedCycles;
    anchor = (anchor + elapsed * TICKS_PER_SECOND) & RTC_MASK; /* keep the fraction for next time */

    /* Advance synchronized host Unix clock in RAM while saturating at year 9999 ceiling. */
    if (unixSeconds != 0u) /* clock synced: advance it, saturating at 9999-12-31 23:59:59 */
    {
        const uint64_t lastCivilSecond = 253402300799ULL;
        unixSeconds = elapsed > lastCivilSecond - unixSeconds ? lastCivilSecond : unixSeconds + elapsed;
    }

    /* Saturating increment of cumulative power-on uptime seconds. */
    seconds = elapsed > UINT32_MAX - seconds ? UINT32_MAX : seconds + (uint32_t)elapsed; /* saturating add */

    /* Never overwrite unreadable NV records so post-mortem forensics stay intact. */
    if (status == 1u) /* stored record unreadable: never overwrite it */
    {
        return;
    }

    /* Checkpoint whenever a whole cycle completes or the checkpoint timer expires. */
    bool cycleDue = cycles > savedCycles && (status != 2u || elapsed > 0u);
    if (!cycleDue && elapsed < secondsToCheckpoint) /* checkpoint not due yet */
    {
        secondsToCheckpoint -= (uint16_t)elapsed;

        return;
    }

    BmsUsage_Checkpoint(cycles, progress);
}

/**
 * @brief Return cumulative power-on uptime seconds (telemetry frame 0xA9[16..19]).
 */
uint32_t BmsUsage_Seconds(void)
{
    return seconds;
}

/**
 * @brief Return usage NVM health byte: 0 OK, 1 unreadable record, 2 write failure (0xA8[15]).
 */
uint8_t BmsUsage_StorageStatus(void)
{
    return status;
}

/**
 * @brief Synchronize RAM Unix epoch seconds from host command 0x13 (year <= 9999).
 *
 * @param[in] value  Unix UTC seconds passed from 9-byte command 0x13.
 *
 * @return true if valid non-zero civil timestamp; false if 0 or > year 9999.
 */
bool BmsUsage_SetEpoch(uint64_t value)
{
    /* Civil UTC seconds through 9999-12-31, excluding the unsynced sentinel. */
    if (value == 0u || value > 253402300799ULL)
    {
        return false;
    }

    unixSeconds = value; /* advances in BmsUsage_Update */

    return true;
}

/**
 * @brief Return synchronized Unix seconds, or 0 before command 0x13 synchronization.
 */
uint64_t BmsUsage_Epoch(void)
{
    return unixSeconds;
}
