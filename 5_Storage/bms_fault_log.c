/**
 * @file  bms_fault_log.c
 * @brief Fault log in NV (see bms_fault_log.h). BLE task only.
 *
 * Application subitems hold the latest 100 records. Older BLE records age out by sequence.
 */
#include "bms_fault_log.h"

#include <string.h> /* memset */

#include "ti/common/nv/nvintf.h"                       /* NVINTF_NOTFOUND          */
#include "ti/ble/stack_util/icall/app/icall_ble_api.h" /* osal_snv_read / _write   */

#include <ti/common/nv/nvocmp.h>
#include "bms_crc.h"       /* CRC16-CCITT                     */
#include "bms_nv_layout.h" /* BMS_NV_FAULT_LOG_FIRST/_LAST    */

/*============================================================================*/
/*                                 LAYOUT                                     */
/*============================================================================*/

/* The CRC covers bytes 0..45: everything before the crc field itself. */
#define LOG_CRC_BYTES (offsetof(BmsFaultLog_Record, crc))

/* The record is sent over BLE as three 16-byte frame payloads (0xAC), so its
 * size and field offsets are part of the protocol: checked at compile time. */
_Static_assert(sizeof(BmsFaultLog_Record) == 48u, "fault record is 48 bytes on the wire");
_Static_assert(offsetof(BmsFaultLog_Record, batteryStatus) == 20u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, safety) == 36u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, version) == 44u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, crc) == 46u, "record layout");
_Static_assert((BMS_NV_FAULT_LOG_LAST - BMS_NV_FAULT_LOG_FIRST + 1) == BMS_FAULT_LOG_LEGACY_DEPTH, "slots 0..31");
_Static_assert((BMS_NV_FAULT_LOG_LAST - BMS_NV_FAULT_LOG_FIRST + 1) +
                       (BMS_NV_FAULT_LOG_EXT_LAST - BMS_NV_FAULT_LOG_EXT_FIRST + 1) ==
                   44u,
               "one NV item per slot");
_Static_assert(BMS_FAULT_LOG_DEPTH <= 255u, "slot and age are uint8_t");
_Static_assert(BMS_FAULT_LOG_BOOT_TOKENS <= BMS_FAULT_LOG_BURST, "token bucket");

#define LOG_FLAG_MEASURED   (1u << 0) /* flags bit 0: the measurement fields are valid */
#define LOG_FLAG_REG2_SHIFT (1u)      /* flags bits 2..1: REG2 commanded state           */

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsFaultLog_Record log_buf; /* the one record buffer: write or read-out */
static bool log_held;              /* read-out in progress: writes wait         */
static uint32_t log_lastSeq;       /* newest valid sequence (0 = log empty)     */
static uint32_t log_pending;       /* fault bits waiting to be written          */
static uint8_t log_pendingBatches; /* Note() calls with new bits since the last record */
static uint8_t log_stored;         /* valid records (at most the depth)         */
static uint8_t log_tokens;         /* writes allowed now (token bucket)         */
static uint8_t log_status;         /* BMS_FAULT_LOG_ST_* bits                   */
static uint16_t log_writeFailures; /* failed writes since start (saturating)    */
static uint16_t log_mergedTotal;   /* batches merged since start (saturating)   */
static uint32_t log_refillAt;      /* uptime s of the next token */
static uint32_t log_nextWriteAt;   /* uptime s of the earliest write */

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

/* Wrap-safe "now is at or after when" for 32-bit seconds. */
static bool Log_Reached(uint32_t now, uint32_t when)
{
    return ((int32_t)(now - when) >= 0);
}

/* CRC16 of the record's first 46 bytes. */
static uint16_t Log_Crc(const BmsFaultLog_Record *record)
{
    return BmsCrc16(record, LOG_CRC_BYTES);
}

/* NV item of a slot: 0..31 the original IDs, 32..43 the IDs after the configuration. */
static osalSnvId_t Log_Id(uint8_t slot)
{
    return (osalSnvId_t)((slot < BMS_FAULT_LOG_LEGACY_DEPTH)
                             ? ((uint32_t)BMS_NV_FAULT_LOG_FIRST + slot)
                             : ((uint32_t)BMS_NV_FAULT_LOG_EXT_FIRST + (slot - BMS_FAULT_LOG_LEGACY_DEPTH)));
}

/* NVOCMP application item with one independently atomic subitem per slot.
 * Older firmware used BLE customer IDs; keep reading those during migration. */
static NVINTF_nvFuncts_t log_nv;
static NVINTF_itemID_t Log_AppId(uint8_t slot)
{
    NVINTF_itemID_t id = { .systemID = NVINTF_SYSID_APP, .itemID = 1u, .subID = slot };
    return id;
}

static bool Log_Valid(void)
{
    return log_buf.seq && log_buf.version == BMS_FAULT_LOG_VERSION && Log_Crc(&log_buf) == log_buf.crc;
}

static bool Log_ReadSeq(uint8_t slot, uint32_t seq)
{
    return log_nv.readItem(Log_AppId(slot), 0, sizeof(log_buf), &log_buf) == SUCCESS &&
           Log_Valid() && log_buf.seq == seq;
}

static bool Log_Find(uint32_t seq)
{
    if (Log_ReadSeq(seq % BMS_FAULT_LOG_DEPTH, seq)) return true;
    const uint8_t depths[] = {44u, 32u};
    for (unsigned i = 0; i < sizeof(depths); ++i)
    {
        if (osal_snv_read(Log_Id(seq % depths[i]), sizeof(log_buf), &log_buf) == SUCCESS &&
            Log_Valid() && log_buf.seq == seq) return true;
    }
    return false;
}

/* Build the next record in log_buf from the pending faults and the reading. */
static void Log_Fill(const BmsAfe_Reading *reading, uint64_t epoch, uint32_t nowS, uint8_t periphFaults)
{
    uint8_t channel;           /* AFE channel / NTC pin index        */
    uint16_t minMv = 0xFFFFu;  /* lowest used cell (0xFFFF = none)   */
    uint16_t maxMv = 0u;       /* highest used cell                  */
    int16_t minDc = INT16_MAX; /* coldest measured NTC, 0.1 degC     */
    int16_t maxDc = INT16_MIN; /* hottest measured NTC, 0.1 degC     */

    (void)memset(&log_buf, 0, sizeof(log_buf));                                           /* unused fields read 0     */
    log_buf.seq = log_lastSeq + 1u;                                                       /* bytes 0..3               */
   
    log_buf.epoch = (epoch > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)epoch;              /* 4..7, 32-bit until 2106  */
   
    log_buf.uptimeS = nowS;                                                               /* 8..11                    */
   
    log_buf.newFaults = log_pending;                                                      /* 12..15, the trigger      */
   
    log_buf.periphFaults = periphFaults;                                                  /* 41                       */
   
    log_buf.merged = (log_pendingBatches > 0u) ? (uint8_t)(log_pendingBatches - 1u) : 0u; /* 43: extra batches */
    log_buf.version = BMS_FAULT_LOG_VERSION;                                              /* 44                       */

    if (reading != NULL) /* a reading exists: fill the measurement fields */
    {
        log_buf.activeFaults = reading->activeAfeFaults; /* 16..19 */
        log_buf.batteryStatus = reading->batteryStatus;  /* 20..21 */
        log_buf.alarmStatus = reading->alarmStatus;      /* 22..23 */
        /* 28..29: stack in 10 mV fits 16 bits up to 655 V */
        log_buf.stack10mV = (uint16_t)(((reading->stackMv / 10u) > 0xFFFFu) ? 0xFFFFu : (reading->stackMv / 10u));
        
        log_buf.dieTempDc = reading->dieTempDc;         /* 30..31            */
        log_buf.safety[0] = reading->safety[1];         /* 36: Safety Status A */
        log_buf.safety[1] = reading->safety[3];         /* 37: Safety Status B */
       
        log_buf.safety[2] = reading->safety[5];         /* 38: Safety Status C */
        log_buf.afeState = reading->state;              /* 39                */
        
        log_buf.lastError = reading->lastError;         /* 40                */
        log_buf.busRecoveries = reading->busRecoveries; /* 42                */
        /* 45: bit 0 measured, bits 2..1 REG2 commanded state (BmsAfe_Reg2Live, 0..3) */
        log_buf.flags = (uint8_t)(LOG_FLAG_MEASURED | ((reading->reg2Live & 3u) << LOG_FLAG_REG2_SHIFT));

        for (channel = 0u; channel < BMS_AFE_CHANNELS; channel++) /* lowest/highest of the used cells */
        {
            if ((reading->cellMap & (1u << channel)) != 0u) /* used on this pack */
            {
                uint16_t mv = (reading->channelMv[channel] > 0) ? (uint16_t)reading->channelMv[channel] : 0u;
                minMv = (mv < minMv) ? mv : minMv;
                maxMv = (mv > maxMv) ? mv : maxMv;
            }
        }

        log_buf.minCellMv = (minMv == 0xFFFFu) ? 0u : minMv; /* 24..25 (0 = no cell) */
        log_buf.maxCellMv = maxMv;                           /* 26..27               */

        if (reading->ntcMeasured == true) /* NTC values valid (settings verified on the AFE) */
        {
            /* Same pins as the 0xAA mask 0x3D: TS2 (index 1) is disabled. */
            for (channel = 0u; channel < (uint8_t)(sizeof(reading->ntcDc) / sizeof(reading->ntcDc[0])); channel++)
            {
                if (channel != 1u) /* skip TS2 */
                {
                    minDc = (reading->ntcDc[channel] < minDc) ? reading->ntcDc[channel] : minDc;
                    maxDc = (reading->ntcDc[channel] > maxDc) ? reading->ntcDc[channel] : maxDc;
                }
            }

            log_buf.minNtcDc = minDc; /* 32..33 */
            log_buf.maxNtcDc = maxDc; /* 34..35 */
        }
    }

    log_buf.crc = Log_Crc(&log_buf); /* 46..47, last */
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/* BLE task, once: scan current and legacy slots for the newest valid record. */
void BmsFaultLog_Init(uint32_t nowS)
{
    uint8_t slot;
    int rc;       /* NV read status */

    log_lastSeq = 0u;
   
    log_stored = 0u;
    log_status = 0u;
    log_held = false;
   
    log_pending = 0u;
    log_pendingBatches = 0u;
   
    log_writeFailures = 0u;
    log_mergedTotal = 0u;
   
    log_tokens = BMS_FAULT_LOG_BOOT_TOKENS;           /* 2: a reset loop cannot spend the burst */
    log_refillAt = nowS + BMS_FAULT_LOG_REFILL_S;     /* first refill in 10 minutes             */
    log_nextWriteAt = nowS + BMS_FAULT_LOG_SPACING_S; /* first write 10 s after start           */

    NVOCMP_loadApiPtrsMin(&log_nv);
    for (slot = 0u; slot < BMS_FAULT_LOG_DEPTH; ++slot)
    {
        rc = log_nv.readItem(Log_AppId(slot), 0, sizeof(log_buf), &log_buf);
        if (rc == SUCCESS && Log_Valid() && log_buf.seq % BMS_FAULT_LOG_DEPTH == slot &&
            log_buf.seq > log_lastSeq) log_lastSeq = log_buf.seq;
        if (rc != SUCCESS && rc != NVINTF_NOTFOUND) log_status |= BMS_FAULT_LOG_ST_READ_ERROR;
        if (slot >= 44u) continue;
        rc = osal_snv_read(Log_Id(slot), sizeof(log_buf), &log_buf);
        if (rc == SUCCESS && Log_Valid() && (log_buf.seq % 44u == slot || log_buf.seq % 32u == slot) &&
            log_buf.seq > log_lastSeq) log_lastSeq = log_buf.seq;
        if (rc != SUCCESS && rc != NVINTF_NOTFOUND) log_status |= BMS_FAULT_LOG_ST_READ_ERROR;
    }
    for (slot = 0; slot < BMS_FAULT_LOG_DEPTH && slot < log_lastSeq; ++slot)
        if (Log_Find(log_lastSeq - slot)) ++log_stored;
}

/* BLE task: fault bits that rose (from BmsAfe_TakeFaultEdges); 0 = none. */
void BmsFaultLog_Note(uint32_t risen)
{
    if (risen == 0u) /* nothing new */
    {
        return;
    }

    if ((log_pending != 0u) && (log_mergedTotal < 0xFFFFu)) /* folded into a record already waiting */
    {
        log_mergedTotal++;
    }

    log_pending |= risen; /* never dropped: merged into the next record */

    if (log_pendingBatches < 0xFFu)
    {
        log_pendingBatches++;
    }
}

/* BLE task: refill tokens; true when a record is waiting and may be written now. */
bool BmsFaultLog_Due(uint32_t nowS)
{
    /* Refill: one token per period, catching up after a long gap, up to the burst. */
    while ((log_tokens < BMS_FAULT_LOG_BURST) && (Log_Reached(nowS, log_refillAt) == true))
    {
        log_tokens++;
        log_refillAt += BMS_FAULT_LOG_REFILL_S;
    }

    if (log_tokens >= BMS_FAULT_LOG_BURST) /* full: the next token is a whole period from now */
    {
        log_refillAt = nowS + BMS_FAULT_LOG_REFILL_S;
    }

    /* Pending faults, no read-out holding the buffer, a token, and 10 s since the last write. */
    return (log_pending != 0u) && (log_held == false) && (log_tokens > 0u) &&
           (Log_Reached(nowS, log_nextWriteAt) == true);
}

/* BLE task: write the waiting record, then read it back. */
bool BmsFaultLog_Write(const BmsAfe_Reading *reading, uint64_t epoch, uint32_t nowS, uint8_t periphFaults)
{
    uint8_t slot; /* NV slot of this sequence    */
    uint16_t crc; /* CRC as written              */
    uint32_t seq; /* sequence as written         */
    bool ok;      /* written and read back intact */

    if (BmsFaultLog_Due(nowS) == false) /* not allowed now */
    {
        return false;
    }

    bool replaces = log_lastSeq >= BMS_FAULT_LOG_DEPTH &&
                    Log_Find(log_lastSeq + 1u - BMS_FAULT_LOG_DEPTH);
    Log_Fill(reading, epoch, nowS, periphFaults);
    seq = log_buf.seq; /* kept: log_buf is reused for the read-back */
    crc = log_buf.crc;
    slot = (uint8_t)(seq % BMS_FAULT_LOG_DEPTH); /* the ring position */

    /* Each attempt costs a token, success or not: a failing flash cannot be hammered. */
    log_tokens--;
    log_nextWriteAt = nowS + BMS_FAULT_LOG_SPACING_S;

    ok = (log_nv.writeItem(Log_AppId(slot), sizeof(log_buf), &log_buf) == SUCCESS);

    /* Read back: the stored copy must be intact and be this record. */
    ok = ok && (Log_ReadSeq(slot, seq) == true) && (log_buf.crc == crc);

    if (ok == false) /* faults stay pending; the next attempt needs another token */
    {
        log_status |= BMS_FAULT_LOG_ST_WRITE_ERROR;

        if (log_writeFailures < 0xFFFFu)
        {
            log_writeFailures++;
        }

        return false;
    }

    log_status &= (uint8_t)~BMS_FAULT_LOG_ST_WRITE_ERROR; /* the last write is good */
    log_lastSeq = seq;
    
    log_stored = (!replaces && log_stored < BMS_FAULT_LOG_DEPTH) ? (uint8_t)(log_stored + 1u) : log_stored;
    
    log_pending = 0u; /* all waiting faults are in this record */
    log_pendingBatches = 0u;

    return true;
}

/* BLE task: record @p age places back from the newest; holds the buffer. */
const BmsFaultLog_Record *BmsFaultLog_Read(uint8_t age)
{
    uint32_t seq; /* sequence asked for */


    if ((age >= BMS_FAULT_LOG_DEPTH) || ((uint32_t)age >= log_lastSeq)) /* beyond the ring or the log */
    {
        return NULL;
    }

    seq = log_lastSeq - age;
    log_held = true; /* writes wait until BmsFaultLog_Release */

    /* Its slot now, else where firmware up to 0.6.1 put it (exact sequence either way). */
    if (!Log_Find(seq))
    {
        log_held = false; /* missing, damaged or overwritten: nothing to hold */

        return NULL;
    }

    return &log_buf;
}

/* BLE task: read-out finished (all three 0xAC frames sent). */
void BmsFaultLog_Release(void)
{
    log_held = false;
}

/* Summary for the 0x16 ACK. */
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
