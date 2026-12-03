#include "bms_usage.h"
#include "bms_crc.h"
#include <stdbool.h>
#include "bms_nv_layout.h"
#include <ti/common/nv/nvintf.h>

#define USAGE_ID           BMS_NV_USAGE
#define RTC_MASK           0xFFFFFFFFFFFFULL
#define TICKS_PER_SECOND   125000u
#define CHECKPOINT_SECONDS 3600u

typedef struct
{
    uint32_t seconds;
    uint16_t version;
    uint16_t crc;
} UsageRecord;

_Static_assert(sizeof(UsageRecord) == 8u && offsetof(UsageRecord, crc) == 6u, "usage record v1");
_Static_assert(USAGE_ID <= BLE_NVID_CUST_END, "usage NV ID outside customer range");

static uint64_t anchor;
static uint64_t unixSeconds; /* zero until host sync; independent of saved usage */
static uint32_t seconds;
static uint16_t secondsToCheckpoint;
static uint8_t status;

void BmsUsage_Start(uint64_t now)
{
    UsageRecord record;
    uint8_t rc = osal_snv_read(USAGE_ID, sizeof(record), &record);
    anchor = now;
    unixSeconds = 0;
    seconds = 0;
    bool writable = rc == NVINTF_NOTFOUND;

    if (rc == SUCCESS && record.version == 1u && record.crc == BmsCrc16(&record, offsetof(UsageRecord, crc)))
    {
        seconds = record.seconds;
        writable = true;
    }

    status = writable ? 0u : 1u;
    secondsToCheckpoint = CHECKPOINT_SECONDS;
}

void BmsUsage_Update(uint64_t now)
{
    uint64_t elapsed = ((now - anchor) & RTC_MASK) / TICKS_PER_SECOND;
    UsageRecord record;

    if (elapsed == 0)
    {
        return;
    }

    anchor = (anchor + elapsed * TICKS_PER_SECOND) & RTC_MASK;

    if (unixSeconds != 0u)
    {
        const uint64_t lastCivilSecond = 253402300799ULL;
        unixSeconds = elapsed > lastCivilSecond - unixSeconds ? lastCivilSecond : unixSeconds + elapsed;
    }

    if (seconds == UINT32_MAX)
    {
        return;
    }

    seconds = elapsed > UINT32_MAX - seconds ? UINT32_MAX : seconds + (uint32_t)elapsed;

    if (status == 1u)
    {
        return;
    }

    if (elapsed < secondsToCheckpoint)
    {
        secondsToCheckpoint -= (uint16_t)elapsed;

        return;
    }

    secondsToCheckpoint = CHECKPOINT_SECONDS;
    record.seconds = seconds;
    record.version = 1;
    record.crc = BmsCrc16(&record, offsetof(UsageRecord, crc));
    UsageRecord check;
    status = 2u;

    if (osal_snv_write(USAGE_ID, sizeof(record), &record) == SUCCESS &&
        osal_snv_read(USAGE_ID, sizeof(check), &check) == SUCCESS && check.version == record.version &&
        check.seconds == record.seconds && check.crc == record.crc)
    {
        status = 0u;
    }
}

uint32_t BmsUsage_Seconds(void)
{
    return seconds;
}

uint8_t BmsUsage_StorageStatus(void)
{
    return status;
}

bool BmsUsage_SetEpoch(uint64_t value)
{
    /* Civil UTC seconds through 9999-12-31, excluding the unsynced sentinel. */
    if (value == 0u || value > 253402300799ULL)
    {
        return false;
    }

    unixSeconds = value;

    return true;
}

uint64_t BmsUsage_Epoch(void)
{
    return unixSeconds;
}
