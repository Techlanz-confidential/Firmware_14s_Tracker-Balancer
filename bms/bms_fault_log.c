/**
 * @file  bms_fault_log.c
 * @brief Fault log in NV (see bms_fault_log.h). BLE task only.
 */
#include "bms_fault_log.h"

#include <string.h>

#include "ti/common/nv/nvintf.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

#include "bms_crc.h"
#include "bms_nv_layout.h"

/*============================================================================*/
/*                                 LAYOUT                                     */
/*============================================================================*/

#define LOG_CRC_BYTES (offsetof(BmsFaultLog_Record, crc))

_Static_assert(sizeof(BmsFaultLog_Record) == 48u, "fault record is 48 bytes on the wire");
_Static_assert(offsetof(BmsFaultLog_Record, batteryStatus) == 20u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, safety) == 36u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, version) == 44u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, crc) == 46u, "record layout");
_Static_assert((BMS_NV_FAULT_LOG_LAST - BMS_NV_FAULT_LOG_FIRST + 1) == BMS_FAULT_LOG_DEPTH, "one NV item per slot");
_Static_assert(BMS_FAULT_LOG_BOOT_TOKENS <= BMS_FAULT_LOG_BURST, "token bucket");

#define LOG_FLAG_MEASURED   (1u << 0)
#define LOG_FLAG_REG2_SHIFT (1u)

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsFaultLog_Record log_buf; /* the one record buffer: write or read-out */
static bool log_held;              /* read-out in progress: writes wait         */
static uint32_t log_lastSeq;
static uint32_t log_pending;
static uint8_t log_pendingBatches;
static uint8_t log_stored;
static uint8_t log_tokens;
static uint8_t log_status;
static uint16_t log_writeFailures;
static uint16_t log_mergedTotal;
static uint32_t log_refillAt;    /* uptime s of the next token */
static uint32_t log_nextWriteAt; /* uptime s of the earliest write */

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

static bool Log_Reached(uint32_t now, uint32_t when)
{
    return ((int32_t)(now - when) >= 0);
}

static uint16_t Log_Crc(const BmsFaultLog_Record *record)
{
    return BmsCrc16(record, LOG_CRC_BYTES);
}

/* A record is trusted only with its own CRC, version and sequence for this slot. */
static bool Log_Valid(const BmsFaultLog_Record *record, uint8_t slot)
{
    return (record->seq != 0u) && (record->version == BMS_FAULT_LOG_VERSION) &&
           ((record->seq % BMS_FAULT_LOG_DEPTH) == slot) && (Log_Crc(record) == record->crc);
}

/* @return SUCCESS, NVINTF_NOTFOUND or another error; log_buf holds the slot. */
static int Log_ReadSlot(uint8_t slot)
{
    return (int)osal_snv_read((osalSnvId_t)(BMS_NV_FAULT_LOG_FIRST + slot), (osalSnvLen_t)sizeof(log_buf), &log_buf);
}

static void Log_Fill(const BmsAfe_Reading *reading, uint64_t epoch, uint32_t nowS, uint8_t periphFaults)
{
    uint8_t channel;
    uint16_t minMv = 0xFFFFu;
    uint16_t maxMv = 0u;
    int16_t minDc = INT16_MAX;
    int16_t maxDc = INT16_MIN;

    (void)memset(&log_buf, 0, sizeof(log_buf));
    log_buf.seq = log_lastSeq + 1u;
    log_buf.epoch = (epoch > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)epoch;
    log_buf.uptimeS = nowS;
    log_buf.newFaults = log_pending;
    log_buf.periphFaults = periphFaults;
    log_buf.merged = (log_pendingBatches > 0u) ? (uint8_t)(log_pendingBatches - 1u) : 0u;
    log_buf.version = BMS_FAULT_LOG_VERSION;

    if (reading != NULL)
    {
        log_buf.activeFaults = reading->activeAfeFaults;
        log_buf.batteryStatus = reading->batteryStatus;
        log_buf.alarmStatus = reading->alarmStatus;
        log_buf.stack10mV = (uint16_t)(((reading->stackMv / 10u) > 0xFFFFu) ? 0xFFFFu : (reading->stackMv / 10u));
        log_buf.dieTempDc = reading->dieTempDc;
        log_buf.safety[0] = reading->safety[1]; /* Safety Status A */
        log_buf.safety[1] = reading->safety[3]; /* Safety Status B */
        log_buf.safety[2] = reading->safety[5]; /* Safety Status C */
        log_buf.afeState = reading->state;
        log_buf.lastError = reading->lastError;
        log_buf.busRecoveries = reading->busRecoveries;
        log_buf.flags = (uint8_t)(LOG_FLAG_MEASURED | ((reading->reg2Live & 3u) << LOG_FLAG_REG2_SHIFT));

        for (channel = 0u; channel < BMS_AFE_CHANNELS; channel++)
        {
            if ((reading->cellMap & (1u << channel)) != 0u)
            {
                uint16_t mv = (reading->channelMv[channel] > 0) ? (uint16_t)reading->channelMv[channel] : 0u;
                minMv = (mv < minMv) ? mv : minMv;
                maxMv = (mv > maxMv) ? mv : maxMv;
            }
        }

        log_buf.minCellMv = (minMv == 0xFFFFu) ? 0u : minMv;
        log_buf.maxCellMv = maxMv;

        if (reading->ntcMeasured == true)
        {
            /* Same pins as the 0xAA mask 0x3D: TS2 (index 1) is disabled. */
            for (channel = 0u; channel < (uint8_t)(sizeof(reading->ntcDc) / sizeof(reading->ntcDc[0])); channel++)
            {
                if (channel != 1u)
                {
                    minDc = (reading->ntcDc[channel] < minDc) ? reading->ntcDc[channel] : minDc;
                    maxDc = (reading->ntcDc[channel] > maxDc) ? reading->ntcDc[channel] : maxDc;
                }
            }

            log_buf.minNtcDc = minDc;
            log_buf.maxNtcDc = maxDc;
        }
    }

    log_buf.crc = Log_Crc(&log_buf);
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

void BmsFaultLog_Init(uint32_t nowS)
{
    uint8_t slot;
    int rc;

    log_lastSeq = 0u;
    log_stored = 0u;
    log_status = 0u;
    log_held = false;
    log_pending = 0u;
    log_pendingBatches = 0u;
    log_writeFailures = 0u;
    log_mergedTotal = 0u;
    log_tokens = BMS_FAULT_LOG_BOOT_TOKENS;
    log_refillAt = nowS + BMS_FAULT_LOG_REFILL_S;
    log_nextWriteAt = nowS + BMS_FAULT_LOG_SPACING_S;

    for (slot = 0u; slot < BMS_FAULT_LOG_DEPTH; slot++)
    {
        rc = Log_ReadSlot(slot);

        if (rc == SUCCESS)
        {
            if (Log_Valid(&log_buf, slot) == true)
            {
                log_stored++;
                log_lastSeq = (log_buf.seq > log_lastSeq) ? log_buf.seq : log_lastSeq;
            }
        }
        else if (rc != NVINTF_NOTFOUND)
        {
            log_status |= BMS_FAULT_LOG_ST_READ_ERROR;
        }
        else
        {
            /* Never written. */
        }
    }

    (void)memset(&log_buf, 0, sizeof(log_buf));
}

void BmsFaultLog_Note(uint32_t risen)
{
    if (risen == 0u)
    {
        return;
    }

    if ((log_pending != 0u) && (log_mergedTotal < 0xFFFFu))
    {
        log_mergedTotal++;
    }

    log_pending |= risen;

    if (log_pendingBatches < 0xFFu)
    {
        log_pendingBatches++;
    }
}

bool BmsFaultLog_Due(uint32_t nowS)
{
    /* Refill: one token per period, catching up after a long gap, up to the burst. */
    while ((log_tokens < BMS_FAULT_LOG_BURST) && (Log_Reached(nowS, log_refillAt) == true))
    {
        log_tokens++;
        log_refillAt += BMS_FAULT_LOG_REFILL_S;
    }

    if (log_tokens >= BMS_FAULT_LOG_BURST)
    {
        log_refillAt = nowS + BMS_FAULT_LOG_REFILL_S;
    }

    return (log_pending != 0u) && (log_held == false) && (log_tokens > 0u) &&
           (Log_Reached(nowS, log_nextWriteAt) == true);
}

bool BmsFaultLog_Write(const BmsAfe_Reading *reading, uint64_t epoch, uint32_t nowS, uint8_t periphFaults)
{
    uint8_t slot;
    uint16_t crc;
    uint32_t seq;
    bool ok;

    if (BmsFaultLog_Due(nowS) == false)
    {
        return false;
    }

    Log_Fill(reading, epoch, nowS, periphFaults);
    seq = log_buf.seq;
    crc = log_buf.crc;
    slot = (uint8_t)(seq % BMS_FAULT_LOG_DEPTH);

    /* Each attempt costs a token, success or not: a failing flash cannot be hammered. */
    log_tokens--;
    log_nextWriteAt = nowS + BMS_FAULT_LOG_SPACING_S;

    ok = (osal_snv_write((osalSnvId_t)(BMS_NV_FAULT_LOG_FIRST + slot), (osalSnvLen_t)sizeof(log_buf), &log_buf) ==
          SUCCESS);

    /* Read back: the stored copy must be intact and be this record. */
    ok = ok && (Log_ReadSlot(slot) == SUCCESS) && (Log_Valid(&log_buf, slot) == true) && (log_buf.seq == seq) &&
         (log_buf.crc == crc);

    if (ok == false)
    {
        log_status |= BMS_FAULT_LOG_ST_WRITE_ERROR;

        if (log_writeFailures < 0xFFFFu)
        {
            log_writeFailures++;
        }

        return false;
    }

    log_status &= (uint8_t)~BMS_FAULT_LOG_ST_WRITE_ERROR;
    log_lastSeq = seq;
    log_stored = (log_stored < BMS_FAULT_LOG_DEPTH) ? (uint8_t)(log_stored + 1u) : log_stored;
    log_pending = 0u;
    log_pendingBatches = 0u;

    return true;
}

const BmsFaultLog_Record *BmsFaultLog_Read(uint8_t age)
{
    uint32_t seq;
    uint8_t slot;

    if ((age >= BMS_FAULT_LOG_DEPTH) || ((uint32_t)age >= log_lastSeq))
    {
        return NULL;
    }

    seq = log_lastSeq - age;
    slot = (uint8_t)(seq % BMS_FAULT_LOG_DEPTH);
    log_held = true;

    if ((Log_ReadSlot(slot) != SUCCESS) || (Log_Valid(&log_buf, slot) == false) || (log_buf.seq != seq))
    {
        log_held = false;

        return NULL;
    }

    return &log_buf;
}

void BmsFaultLog_Release(void)
{
    log_held = false;
}

void BmsFaultLog_GetSummary(BmsFaultLog_Summary *out)
{
    if (out == NULL)
    {
        return;
    }

    out->lastSeq = log_lastSeq;
    out->pendingFaults = log_pending;
    out->writeFailures = log_writeFailures;
    out->mergedTotal = log_mergedTotal;
    out->stored = log_stored;
    out->tokens = log_tokens;
    out->status = log_status;
}
