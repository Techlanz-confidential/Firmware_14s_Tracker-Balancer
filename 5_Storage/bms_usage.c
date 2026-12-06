/**
 * @file  bms_usage.c
 * @brief Usage counter (seconds powered) with an hourly NV checkpoint, and the
 *        RAM Unix clock set by the phone (command 0x13). BLE task only.
 *
 * Time base: the RTC's 48-bit counter in 8 us units (RTCGet48BitTime8Us),
 * which keeps running in standby, so whole seconds are counted exactly
 * whatever the BLE task's timer period is.
 */
#include "bms_usage.h"
#include <string.h>
#include "bms_crc.h"             /* CRC16 of the NV record           */
#include <stdbool.h>             /* bool                             */
#include "bms_nv_layout.h"       /* NV item id BMS_NV_USAGE       */
#include <ti/common/nv/nvintf.h> /* NVINTF_NOTFOUND          */

#define USAGE_ID           BMS_NV_USAGE      /* customer NV item for the checkpoint            */
#define RTC_MASK           0xFFFFFFFFFFFFULL /* the RTC counter is 48 bits: wrap-safe deltas  */
#define TICKS_PER_SECOND   125000u           /* 8 us RTC units per second                     */
#define CHECKPOINT_SECONDS 3600u             /* NV write once an hour (flash wear)            */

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
    UsageRecord usage;
    uint32_t cycles;
    uint16_t reserved;
    uint16_t crc;
} UsageRecordV2;
_Static_assert(sizeof(UsageRecordV2) == 16u && offsetof(UsageRecordV2, crc) == 14u, "usage record v2");

static uint32_t savedCycles;
static uint64_t anchor;              /* RTC value of the last whole second counted                    */
static uint64_t unixSeconds;         /* zero until host sync; independent of saved usage */
static uint32_t seconds;             /* usage seconds (saturates at UINT32_MAX, ~136 years)            */
static uint16_t secondsToCheckpoint; /* seconds left until the next NV write                   */
static uint8_t status;               /* 0 OK, 1 stored record unreadable, 2 last write failed          */

/* BLE task, once: restore usage from NV (or start at 0). @p now RTC 8 us units. */
void BmsUsage_Start(uint64_t now)
{
    UsageRecord record;
    uint8_t rc = osal_snv_read(USAGE_ID, sizeof(record), &record); /* 8 bytes */
    anchor = now;                                                  /* count from here           */
    unixSeconds = 0;                                               /* clock unsynced after reset */
    seconds = 0;
    savedCycles = 1u; /* V003 starts its counter at one. */
    bool writable = rc == NVINTF_NOTFOUND; /* a blank store may be written */

    /* A valid record: version 1 and its CRC over the 6 bytes before the CRC. */
    if (rc == SUCCESS && record.version == 1u && record.crc == BmsCrc16(&record, offsetof(UsageRecord, crc)))
    {
        seconds = record.seconds; /* continue from the checkpoint */
        writable = true;
    }

    if (rc == SUCCESS && record.version == 2u)
    {
        UsageRecordV2 full;
        if (osal_snv_read(USAGE_ID, sizeof(full), &full) == SUCCESS &&
            full.usage.version == 2u && full.cycles >= 1u &&
            full.crc == BmsCrc16(&full, offsetof(UsageRecordV2, crc)))
        {
            seconds = full.usage.seconds;
            savedCycles = full.cycles;
            writable = true;
        }
    }
    status = writable ? 0u : 1u; /* an unreadable record is never overwritten */
    secondsToCheckpoint = CHECKPOINT_SECONDS;
}

/* BLE task, periodically: add the whole seconds elapsed; checkpoint hourly. */
uint32_t BmsUsage_SavedCycles(void)
{
    return savedCycles;
}

static void BmsUsage_Checkpoint(uint32_t cycles)
{
    UsageRecordV2 record = {0}, check;
    record.usage.seconds = seconds;
    record.usage.version = 2u;
    record.cycles = cycles;
    record.crc = BmsCrc16(&record, offsetof(UsageRecordV2, crc));
    secondsToCheckpoint = CHECKPOINT_SECONDS;
    status = 2u;
    if (osal_snv_write(USAGE_ID, sizeof(record), &record) == SUCCESS &&
        osal_snv_read(USAGE_ID, sizeof(check), &check) == SUCCESS &&
        memcmp(&record, &check, sizeof(record)) == 0)
    {
        savedCycles = cycles;
        status = 0u;
    }
}

void BmsUsage_Update(uint64_t now, uint32_t cycles)
{
    uint64_t elapsed = ((now - anchor) & RTC_MASK) / TICKS_PER_SECOND; /* whole seconds, 48-bit wrap-safe */
    if (cycles < savedCycles) cycles = savedCycles;
    anchor = (anchor + elapsed * TICKS_PER_SECOND) & RTC_MASK; /* keep the fraction for next time */

    if (unixSeconds != 0u) /* clock synced: advance it, saturating at 9999-12-31 23:59:59 */
    {
        const uint64_t lastCivilSecond = 253402300799ULL;
        unixSeconds = elapsed > lastCivilSecond - unixSeconds ? lastCivilSecond : unixSeconds + elapsed;
    }

    seconds = elapsed > UINT32_MAX - seconds ? UINT32_MAX : seconds + (uint32_t)elapsed; /* saturating add */

    if (status == 1u) /* stored record unreadable: never overwrite it */
    {
        return;
    }

    bool cycleDue = cycles > savedCycles && (status != 2u || elapsed > 0u);
    if (!cycleDue && elapsed < secondsToCheckpoint) /* checkpoint not due yet */
    {
        secondsToCheckpoint -= (uint16_t)elapsed;

        return;
    }

    BmsUsage_Checkpoint(cycles);
}

/* Usage seconds (telemetry 0xA9 bytes 16..19). */
uint32_t BmsUsage_Seconds(void)
{
    return seconds;
}

/* Storage status (telemetry 0xA8 byte 15): 0 OK, 1 unreadable, 2 write failed. */
uint8_t BmsUsage_StorageStatus(void)
{
    return status;
}

/* Command 0x13: set the RAM Unix clock. @return false if out of range. */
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

/* Unix seconds, 0 if never synced (fault log records, command 0x14). */
uint64_t BmsUsage_Epoch(void)
{
    return unixSeconds;
}
