/**
 * @file  bms_fault_log.c
 * @brief Fault log state machine over a ten-page flash ring (BLE task only).
 *
 * See bms_fault_log.h for the states. RAM: fourteen waiting 48-byte records, one read-out copy,
 * the list of records whose faults are still active, and a few counters.
 *
 *   core SWI: a fault rises or clears -> the reading of that moment is frozen in the core's event ring
 *                                  |
 *   BmsTelemetry_ServiceFaultLog() (BLE task, 300 ms) -> BmsFaultLog_Step()
 *                                  |
 *        +-------------------------+--------------------------+
 *        | rose                                               | cleared
 *   already in an open record?  -- yes --> nothing       waiting record: note the time
 *        | no                                             written record: clear time waits
 *   BmsFaultLog_Capture(): RAM payload in flt_pend[]       |
 *   with only the readings of this kind of fault              |
 *        |                                                    |
 *        +-------------------------+--------------------------+
 *                                  |
 *   first 60 s after boot? -- yes --> transients are dropped, nothing is written
 *                                  | no
 *   clock set by the app? --- no ---> wait
 *                                  | yes
 *   a write token, 1 s since the last write, nobody reading? -- no --> wait
 *                                  | yes
 *   BmsFaultLog_Append(): erase the next page if needed, program 48 bytes, read back, compare
 *                                  |
 *   later BmsFaultLog_CommitClear(): program 6 more bytes, the clear time, into the same record
 *
 *   A record on its way through the flash:  FF FF FF ..  ->  data + CRC, clear time FF  ->  clear time + CRC
 *   Flash bits only go from 1 to 0, so the last step needs no erase.
 */
#include "bms_fault_log.h"

#include <string.h>

#include "1_Init/bms_build_config.h"
#include "bms_crc.h"
#include "bms_flash.h"

/*============================================================================*/
/*                                 LAYOUT                                     */
/*============================================================================*/

#define FLT_REC_BYTES     (sizeof(BmsFaultLog_Record))
#define FLT_PER_PAGE      (BMS_FLASH_PAGE / FLT_REC_BYTES)
#define FLT_CRC_BYTES     (offsetof(BmsFaultLog_Record, crc))
#define FLT_CLEAR_OFFSET  (offsetof(BmsFaultLog_Record, clearEpoch))
#define FLT_CLEAR_BYTES   (FLT_CRC_BYTES - FLT_CLEAR_OFFSET)
#define FLT_CLEAR_CRC_LEN (offsetof(BmsFaultLog_Record, clearCrc) - FLT_CLEAR_OFFSET)
#define FLT_BIT(fault)    (1u << (fault))
#define FLT_BITS          (14u) /* bits 0..13 of the fault map can be in BMS_FAULT_MASK_LOG */
#define FLT_PENDING       (11u) /* snapshots waiting for the clock, a token or a read-out   */
#define FLT_OPEN          (11u) /* written records of active faults: one per loggable fault */

/* The 96-byte records of firmware up to 0.6.55, in the same pages: only their sequence is used. */
#define FLT_OLD_BYTES     (96u)
#define FLT_OLD_FORMAT_AT (77u)
#define FLT_OLD_CRC_AT    (94u)
#define FLT_OLD_EVENT     (4u) /* its crc covers bytes 0..83 */
#define FLT_OLD_EVENT_LEN (84u)

_Static_assert(FLT_REC_BYTES == 48u, "record is 48 bytes (3 x 16 on BLE)");
_Static_assert(offsetof(BmsFaultLog_Record, cycle) == 8u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, fault) == 10u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, info) == 11u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, snap) == 12u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, clearEpoch) == 40u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, clearCrc) == 44u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, crc) == 46u, "record layout");
_Static_assert(FLT_PER_PAGE *BMS_FLASH_LOG_PAGES == BMS_FAULT_LOG_DEPTH, "ring slots");
_Static_assert(FLT_PER_PAGE *(BMS_FLASH_LOG_PAGES - 1u) == BMS_FAULT_LOG_MIN_KEPT, "kept after an erase");
_Static_assert((BMS_FAULT_MASK_LOG >> FLT_BITS) == 0u, "loggable faults are bits 0..13");
_Static_assert(BMS_FAULT_LOG_BOOT_TOKENS <= BMS_FAULT_LOG_BURST, "token bucket");

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

/** @brief A captured record that is not in flash yet. */
typedef struct
{
    /* Sequence, epoch and CRC are only known when written. Do not reserve
     * them in every queue slot. Keep all 14 entries and their original times. */
    FaultPayload snap;
    uint16_t cycle;
    uint8_t fault;
    uint8_t info;
    uint32_t riseS;  /* uptime when it rose     */
    uint32_t clearS; /* uptime when it cleared  */
    bool active;
} BmsFaultLog_Pending;
_Static_assert(sizeof(BmsFaultLog_Pending) <= 44u, "pending fault RAM budget");

/** @brief A record in flash whose clear time is not written yet (seq 0: unused). */
typedef struct
{
    uint32_t seq;
    uint32_t clearS;
    uint16_t slot;
    uint8_t fault;
    bool active;  /* false: write the clear time                              */
    bool resume;  /* from before the reset, not seen active again so far      */
    bool unknown; /* cleared at a time nobody saw: "clear not recorded"       */
} BmsFaultLog_OpenRec;

static BmsFaultLog_Pending flt_pend[FLT_PENDING]; /* oldest first */
static BmsFaultLog_OpenRec flt_open[FLT_OPEN];
static BmsFaultLog_Record flt_read; /* what BmsFaultLog_Read hands out    */
static uint32_t flt_lastSeq;
static uint32_t flt_refillAtS;
static uint32_t flt_nextAtS; /* write spacing                      */
static uint32_t flt_startupEndS;
static uint32_t flt_resumeEndS; /* open records of before the reset: still active? */
static uint32_t flt_viewSeq;    /* what age 0 is during a read-out (0: the newest) */
static uint16_t flt_writeFailures;
static uint16_t flt_lost;   /* faults that found no free snapshot */
static uint8_t flt_pending; /* records waiting in astPend         */
static bool flt_clockSet;
static bool flt_inStartup;
static uint16_t flt_head; /* next slot to write                 */
static uint16_t flt_stored;
static uint8_t flt_tokens;
static uint8_t flt_status;
static bool flt_held;

/*============================================================================*/
/*                              RING HELPERS                                  */
/*============================================================================*/

static bool BmsFaultLog_TimeReached(uint32_t nowS, uint32_t whenS)
{
    return ((int32_t)(nowS - whenS) >= 0);
}

static uint32_t BmsFaultLog_SlotOffset(uint16_t slot)
{
    return ((uint32_t)(slot / FLT_PER_PAGE) * BMS_FLASH_PAGE) + ((uint32_t)(slot % FLT_PER_PAGE) * FLT_REC_BYTES);
}

static const BmsFaultLog_Record *BmsFaultLog_Slot(uint16_t slot)
{
    return (const BmsFaultLog_Record *)(const void *)BmsFlash_LogPtr(BmsFaultLog_SlotOffset(slot));
}

static uint16_t BmsFaultLog_Next(uint16_t slot)
{
    return (uint16_t)((slot + 1u) % BMS_FAULT_LOG_DEPTH);
}

static uint16_t BmsFaultLog_Prev(uint16_t slot)
{
    return (uint16_t)((slot + BMS_FAULT_LOG_DEPTH - 1u) % BMS_FAULT_LOG_DEPTH);
}

/** @brief The clear-time bytes (40..45) of a record. */
static uint8_t *BmsFaultLog_ClearBytes(BmsFaultLog_Record *rec)
{
    return (uint8_t *)rec + FLT_CLEAR_OFFSET;
}

/** @brief A slot holds a complete record of this format. */
static bool BmsFaultLog_IsValid(const BmsFaultLog_Record *rec)
{
    return (rec->seq != 0u) && (rec->seq != UINT32_MAX) && ((rec->info >> 4) == BMS_FAULT_LOG_FORMAT) &&
           (rec->fault < FLT_BITS) && ((BMS_FAULT_MASK_LOG & FLT_BIT(rec->fault)) != 0u) &&
           (BmsCrc16(rec, FLT_CLEAR_OFFSET) == rec->crc);
}

/** @brief Every byte of @p len from @p offset reads 0xFF. */
static bool BmsFaultLog_IsBlank(uint32_t offset, uint32_t len)
{
    const uint8_t *pu8 = BmsFlash_LogPtr(offset);
    uint32_t idx;

    for (idx = 0u; idx < len; idx++)
    {
        if (pu8[idx] != 0xFFu)
        {
            return false;
        }
    }
    return true;
}

/**
 * @brief Store @p rec (seq set) in the next free slot and verify.
 *
 * At a page start a page that is not blank holds the oldest records, or those of older firmware: it is erased.
 * A non-blank slot inside a page is the remains of an interrupted write: skipped.
 */
static bool BmsFaultLog_Append(BmsFaultLog_Record *rec)
{
    uint16_t tries;
    uint16_t slot;
    uint16_t idx;

    rec->crc = BmsCrc16(rec, FLT_CLEAR_OFFSET);

    for (tries = 0u; tries < BMS_FAULT_LOG_DEPTH; tries++)
    {
        slot = flt_head;

        if (((slot % FLT_PER_PAGE) == 0u) &&
            (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(slot), BMS_FLASH_PAGE) == false))
        {
            uint16_t lost = 0u;

            for (idx = slot; idx < (uint16_t)(slot + FLT_PER_PAGE); idx++)
            {
                lost += (BmsFaultLog_IsValid(BmsFaultLog_Slot(idx)) == true) ? 1u : 0u;
            }
            if (BmsFlash_LogErase(BmsFaultLog_SlotOffset(slot)) == false)
            {
                return false; /* retried at the same page next time */
            }
            flt_stored = (flt_stored > lost) ? (uint16_t)(flt_stored - lost) : 0u;
        }

        flt_head = BmsFaultLog_Next(slot);

        if (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(slot), FLT_REC_BYTES) == false)
        {
            continue; /* torn remains: skip */
        }

        if (BmsFlash_LogProgram(BmsFaultLog_SlotOffset(slot), rec, FLT_REC_BYTES) == false)
        {
            return false; /* the slot is spent; the retry goes to the next one */
        }

        flt_lastSeq = rec->seq;
        if (flt_stored < BMS_FAULT_LOG_DEPTH)
        {
            flt_stored++;
        }
        return true;
    }

    return false;
}

bool BmsFaultLog_NeedsErase(void)
{
    uint16_t slot = flt_head;
    uint16_t tries;

    for (tries = 0u; tries < BMS_FAULT_LOG_DEPTH; tries++)
    {
        if (((slot % FLT_PER_PAGE) == 0u) &&
            (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(slot), BMS_FLASH_PAGE) == false))
        {
            return true;
        }
        if (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(slot), FLT_REC_BYTES) == true)
        {
            return false;
        }
        slot = BmsFaultLog_Next(slot);
    }

    return false;
}

/** @brief Highest sequence number of the records older firmware left in the ring (0: none). */
static uint32_t BmsFaultLog_OldSeq(void)
{
    uint32_t newest = 0u;
    uint32_t page;
    uint32_t at;

    for (page = 0u; page < BMS_FLASH_LOG_PAGES; page++)
    {
        for (at = 0u; (at + FLT_OLD_BYTES) <= BMS_FLASH_PAGE; at += FLT_OLD_BYTES)
        {
            const uint8_t *pu8 = BmsFlash_LogPtr((page * BMS_FLASH_PAGE) + at);
            uint8_t format = (uint8_t)(pu8[FLT_OLD_FORMAT_AT] >> 4);
            uint32_t seq;
            uint16_t crc;

            (void)memcpy(&seq, pu8, sizeof(seq));
            (void)memcpy(&crc, &pu8[FLT_OLD_CRC_AT], sizeof(crc));
            if ((format >= 1u) && (format <= FLT_OLD_EVENT) && (seq != UINT32_MAX) && (seq > newest) &&
                (BmsCrc16(pu8, (format == FLT_OLD_EVENT) ? FLT_OLD_EVENT_LEN : FLT_OLD_CRC_AT) == crc))
            {
                newest = seq;
            }
        }
    }
    return newest;
}

/*============================================================================*/
/*                              SNAPSHOT                                      */
/*============================================================================*/

BmsFaultLog_Snap BmsFaultLog_SnapOf(uint8_t fault)
{
    switch (FLT_BIT(fault & 31u))
    {
        case BMS_FAULT_OCC:
        case BMS_FAULT_OCD:
        case BMS_FAULT_SENSOR:
            return BMS_FAULT_SNAP_CURRENT;

        case BMS_FAULT_OVERTEMP:
        case BMS_FAULT_UNDERTEMP:
            return BMS_FAULT_SNAP_TEMP;

        case BMS_FAULT_AFE_HOT:
            return BMS_FAULT_SNAP_AFE;

        default:
            return BMS_FAULT_SNAP_VOLTAGE;
    }
}

/** @brief Pack current in mA from CC3 in userA (currentUnit 1..4 = 0.1, 1, 10, 100 mA). */
static int32_t BmsFaultLog_CurrentMa(const FaultSample *reading)
{
    if (!BMS_CURRENT_SENSING || (reading->currentUnit == 0u))
    {
        return BMS_FAULT_LOG_NO_CURRENT;
    }

    switch (reading->currentUnit)
    {
        case 1u:
            return (int32_t)reading->cc3Current / 10;
        case 2u:
            return (int32_t)reading->cc3Current;
        case 3u:
            return (int32_t)reading->cc3Current * 10;
        case 4u:
            return (int32_t)reading->cc3Current * 100;
        default:
            return BMS_FAULT_LOG_NO_CURRENT;
    }
}

/** @brief The record of fault @p fault as it rises, with the readings that belong to it. */
static void BmsFaultLog_Capture(BmsFaultLog_Pending *rec, uint8_t fault, const FaultSample *reading,
                                uint32_t cycleCount)
{
    uint8_t state = BMS_FAULT_LOG_NO_STATE;
    uint8_t cell = 0u;
    uint8_t idx;

    (void)memset(rec, 0, sizeof(*rec));
    rec->fault = fault;
    rec->cycle = (uint16_t)((cycleCount > UINT16_MAX) ? UINT16_MAX : cycleCount);
    if (reading != NULL)
    {
        state = reading->batteryState;
    }
    rec->info = (uint8_t)((BMS_FAULT_LOG_FORMAT << 4) | (state & 0x0Fu));

    switch (BmsFaultLog_SnapOf(fault))
    {
        case BMS_FAULT_SNAP_CURRENT:
            rec->snap.currentMa = (reading != NULL) ? BmsFaultLog_CurrentMa(reading) : BMS_FAULT_LOG_NO_CURRENT;
            break;

        case BMS_FAULT_SNAP_TEMP:
            for (idx = 0u; idx < BMS_AFE_NTC_COUNT; idx++)
            {
                rec->snap.ntcDc[idx] =
                    ((reading != NULL) && (reading->ntcMeasured == true)) ? reading->ntcDc[idx] : BMS_FAULT_LOG_NO_TEMP;
            }
            break;

        case BMS_FAULT_SNAP_AFE:
            rec->snap.afeDc = (reading != NULL) ? reading->dieTempDc : BMS_FAULT_LOG_NO_TEMP;
            break;

        case BMS_FAULT_SNAP_VOLTAGE:
        default:
            (void)memset(rec->snap.cellMv, 0xFF, sizeof(rec->snap.cellMv));
            for (idx = 0u; (reading != NULL) && (idx < BMS_AFE_CHANNELS) && (cell < BMS_FAULT_LOG_CELLS); idx++)
            {
                if ((reading->cellMap & (1u << idx)) != 0u) /* the pack's cells only, in order */
                {
                    rec->snap.cellMv[cell] = (reading->channelMv[idx] > 0) ? (uint16_t)reading->channelMv[idx] : 0u;
                    cell++;
                }
            }
            break;
    }
}

/** @brief Unix seconds of an event at uptime @p atS. */
static uint32_t BmsFaultLog_EpochAt(uint32_t atS, uint64_t epoch, uint32_t nowS)
{
    uint64_t ago = (uint64_t)(nowS - atS);
    uint64_t at = (epoch > ago) ? (epoch - ago) : epoch;

    return (at > 0xFFFFFFFEull) ? 0xFFFFFFFEu : (uint32_t)at;
}

/** @brief Fill in the clear time (0: it cleared, but nobody saw when) and its CRC. */
static void BmsFaultLog_SealClear(BmsFaultLog_Record *rec, uint32_t clearEpochValue)
{
    rec->clearEpoch = ((clearEpochValue != 0u) && (clearEpochValue < rec->epoch)) ? rec->epoch : clearEpochValue;
    rec->clearCrc = BmsCrc16(BmsFaultLog_ClearBytes(rec), FLT_CLEAR_CRC_LEN);
}

static void BmsFaultLog_CountFailure(void)
{
    flt_status |= BMS_FAULT_LOG_ST_WRITE_ERROR;
    if (flt_writeFailures < UINT16_MAX)
    {
        flt_writeFailures++;
    }
}

/*============================================================================*/
/*                              FAULT EDGES                                   */
/*============================================================================*/

/**
 * @brief Boot: take over the records whose clear time is still blank.
 *
 * A fault that outlasts a reset is still the same fault: it keeps its record and gets its clear
 * time there. Only the newest record of a fault counts, an older one can never be continued.
 */
static void BmsFaultLog_Resume(void)
{
    uint32_t seen = 0u;
    uint32_t below = flt_lastSeq + 1u;
    uint16_t slot = BmsFaultLog_Prev(flt_head);
    uint8_t used = 0u;
    uint16_t step;

    for (step = 0u; (step < BMS_FAULT_LOG_DEPTH) && (seen != BMS_FAULT_MASK_LOG); step++)
    {
        const BmsFaultLog_Record *rec = BmsFaultLog_Slot(slot);

        if ((BmsFaultLog_IsValid(rec) == true) && (rec->seq < below))
        {
            if (((seen & FLT_BIT(rec->fault)) == 0u) && (used < FLT_OPEN) &&
                (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(slot) + (uint32_t)FLT_CLEAR_OFFSET, FLT_CLEAR_BYTES) ==
                 true))
            {
                flt_open[used].seq = rec->seq;
                flt_open[used].fault = rec->fault;
                flt_open[used].slot = slot;
                flt_open[used].active = true;
                flt_open[used].resume = true;
                used++;
            }
            seen |= FLT_BIT(rec->fault);
            below = rec->seq;
        }
        slot = BmsFaultLog_Prev(slot);
    }
}

/** @brief Of @p risen, those that go on from before the reset: they are active again. */
static uint32_t BmsFaultLog_Resumed(uint32_t risen)
{
    uint32_t bits = 0u;
    uint8_t idx;

    for (idx = 0u; idx < FLT_OPEN; idx++)
    {
        BmsFaultLog_OpenRec *open = &flt_open[idx];

        if ((open->resume == true) && ((risen & FLT_BIT(open->fault)) != 0u))
        {
            open->resume = false;
            bits |= FLT_BIT(open->fault);
        }
    }
    return bits;
}

/**
 * @brief The AFE has been measuring long enough: what did not come back ended while the board was
 *        off. Close it without a clear time, so that the next fault of its kind gets a new record.
 */
static void BmsFaultLog_ResumeExpire(uint32_t nowS)
{
    uint8_t idx;

    if (BmsAfe_EngineState() != (uint8_t)BMS_AFE_ST_RUN)
    {
        flt_resumeEndS = nowS + BMS_FAULT_LOG_STARTUP_DELAY_S; /* nothing can be seen yet */
        return;
    }
    if (BmsFaultLog_TimeReached(nowS, flt_resumeEndS) == false)
    {
        return;
    }
    for (idx = 0u; idx < FLT_OPEN; idx++)
    {
        BmsFaultLog_OpenRec *open = &flt_open[idx];

        if (open->resume == true)
        {
            open->resume = false;
            open->active = false;
            open->unknown = true;
        }
    }
}

/** @brief Faults in a record that has not cleared yet. */
static uint32_t BmsFaultLog_Tracked(void)
{
    uint32_t bits = 0u;
    uint8_t idx;

    for (idx = 0u; idx < flt_pending; idx++)
    {
        bits |= flt_pend[idx].active ? FLT_BIT(flt_pend[idx].fault) : 0u;
    }
    for (idx = 0u; idx < FLT_OPEN; idx++)
    {
        bits |= flt_open[idx].active ? FLT_BIT(flt_open[idx].fault) : 0u;
    }
    return bits;
}

/** @brief New faults: a record for each. */
static void BmsFaultLog_Rise(uint32_t edges, const FaultSample *reading, uint32_t nowS, uint32_t cycleCount)
{
    uint8_t fault;

    for (fault = 0u; fault < FLT_BITS; fault++)
    {
        BmsFaultLog_Pending *pend = &flt_pend[flt_pending];

        if ((edges & FLT_BIT(fault)) == 0u)
        {
            continue;
        }
        if (flt_pending == FLT_PENDING)
        {
            if (flt_lost < UINT16_MAX)
            {
                flt_lost++;
            }
            continue;
        }
        flt_pending++;
        BmsFaultLog_Capture(pend, fault, reading, cycleCount);
        pend->active = true;
        pend->riseS = nowS;
    }
}

/** @brief Faults that ended. */
static void BmsFaultLog_Clear(uint32_t edges, uint32_t nowS)
{
    uint8_t idx;

    for (idx = 0u; idx < flt_pending; idx++)
    {
        BmsFaultLog_Pending *pend = &flt_pend[idx];

        if ((pend->active == true) && ((edges & FLT_BIT(pend->fault)) != 0u))
        {
            pend->active = false;
            pend->clearS = nowS;
        }
    }
    for (idx = 0u; idx < FLT_OPEN; idx++)
    {
        BmsFaultLog_OpenRec *open = &flt_open[idx];

        if ((open->active == true) && ((edges & FLT_BIT(open->fault)) != 0u))
        {
            open->active = false;
            open->resume = false;
            open->clearS = nowS;
        }
    }
}

/** @brief Take waiting record @p idx out of the queue. */
static void BmsFaultLog_Remove(uint8_t idx)
{
    flt_pending--;
    for (; idx < flt_pending; idx++)
    {
        flt_pend[idx] = flt_pend[idx + 1u];
    }
}

/** @brief STARTUP: forget the waiting records whose fault is gone. */
static void BmsFaultLog_DropCleared(void)
{
    uint8_t idx = 0u;

    while (idx < flt_pending)
    {
        if (flt_pend[idx].active == false)
        {
            BmsFaultLog_Remove(idx);
        }
        else
        {
            idx++;
        }
    }
}

/*============================================================================*/
/*                              FLASH WRITES                                  */
/*============================================================================*/

/** @brief Remember a written record whose fault is still active (the oldest makes room). */
static void BmsFaultLog_Track(uint16_t slot, const BmsFaultLog_Record *rec)
{
    BmsFaultLog_OpenRec *use = &flt_open[0];
    uint8_t idx;

    for (idx = 1u; idx < FLT_OPEN; idx++)
    {
        if (flt_open[idx].seq < use->seq) /* unused (0) or older */
        {
            use = &flt_open[idx];
        }
    }
    (void)memset(use, 0, sizeof(*use));
    use->seq = rec->seq;
    use->slot = slot;
    use->fault = rec->fault;
    use->active = true;
}

/**
 * @brief Program one clear time into its record. Each record gets it at most once and without
 *        an erase, so it needs no token.
 *
 * @return true if a record was closed (at most one a step).
 */
static bool BmsFaultLog_CommitClear(uint64_t epoch, uint32_t nowS)
{
    uint8_t idx;

    for (idx = 0u; idx < FLT_OPEN; idx++)
    {
        BmsFaultLog_OpenRec *open = &flt_open[idx];
        const BmsFaultLog_Record *rec = BmsFaultLog_Slot(open->slot);
        uint32_t at = BmsFaultLog_SlotOffset(open->slot) + (uint32_t)FLT_CLEAR_OFFSET;

        if ((open->seq == 0u) || (open->active == true) || ((epoch == 0u) && (open->unknown == false)))
        {
            continue;
        }

        /* The ring may have come round and erased it. */
        if ((BmsFaultLog_IsValid(rec) == true) && (rec->seq == open->seq) &&
            (BmsFaultLog_IsBlank(at, FLT_CLEAR_BYTES) == true))
        {
            flt_read = *rec; /* no read-out is in progress (bHeld) */
            BmsFaultLog_SealClear(&flt_read, open->unknown ? 0u : BmsFaultLog_EpochAt(open->clearS, epoch, nowS));
            if (BmsFlash_LogProgram(at, BmsFaultLog_ClearBytes(&flt_read), FLT_CLEAR_BYTES) == false)
            {
                BmsFaultLog_CountFailure(); /* the bytes are spent: "clear not recorded" */
            }
        }
        open->seq = 0u;
        return true;
    }
    return false;
}

/** @brief WAIT_SLOT -> write the oldest waiting record: stamp the real times, append, verify. */
static void BmsFaultLog_Commit(uint64_t epochValue, uint32_t nowS)
{
    BmsFaultLog_Pending *pend = &flt_pend[0];
    /* BLE task only. Step refuses to commit while a reader holds flt_read.
     * SaveNow ends a read-out before flushing. A failed write keeps pend intact. */
    BmsFaultLog_Record *recPtr = &flt_read;
    recPtr->snap = pend->snap;
    recPtr->cycle = pend->cycle;
    recPtr->fault = pend->fault;
    recPtr->info = pend->info;

    recPtr->seq = flt_lastSeq + 1u;
    recPtr->epoch = BmsFaultLog_EpochAt(pend->riseS, epochValue, nowS);
    if (pend->active == false)
    {
        BmsFaultLog_SealClear(recPtr, BmsFaultLog_EpochAt(pend->clearS, epochValue, nowS));
    }
    else
    {
        (void)memset(BmsFaultLog_ClearBytes(recPtr), 0xFF, FLT_CLEAR_BYTES);
    }

    flt_tokens--; /* every attempt costs a token: bounded wear on failures */
    flt_nextAtS = nowS + BMS_FAULT_LOG_SPACING_S;

    if (BmsFaultLog_Append(recPtr) == false)
    {
        BmsFaultLog_CountFailure();
        return; /* stays in WAIT_SLOT with the same snapshot */
    }

    flt_status &= (uint8_t)~BMS_FAULT_LOG_ST_WRITE_ERROR;
    if (pend->active == true)
    {
        BmsFaultLog_Track(BmsFaultLog_Prev(flt_head), recPtr);
    }
    BmsFaultLog_Remove(0u);
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

void BmsFaultLog_Init(uint32_t nowS)
{
    uint16_t slot;

    flt_lastSeq = 0u;
    flt_stored = 0u;
    flt_status = 0u;
    flt_head = 0u;
    flt_held = false;
    flt_writeFailures = 0u;
    flt_lost = 0u;
    flt_tokens = BMS_FAULT_LOG_BOOT_TOKENS;
    flt_refillAtS = nowS + BMS_FAULT_LOG_REFILL_S;
    flt_startupEndS = nowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    flt_nextAtS = flt_startupEndS;
    flt_inStartup = true;
    flt_clockSet = false;
    flt_pending = 0u;

    /* Newest valid record; the next write goes after it. */
    for (slot = 0u; slot < BMS_FAULT_LOG_DEPTH; slot++)
    {
        const BmsFaultLog_Record *rec = BmsFaultLog_Slot(slot);

        if (BmsFaultLog_IsValid(rec) == false)
        {
            continue;
        }
        flt_stored++;
        if (rec->seq > flt_lastSeq)
        {
            flt_lastSeq = rec->seq;
            flt_head = BmsFaultLog_Next(slot);
        }
    }

    if (flt_lastSeq == 0u)
    {
        flt_lastSeq = BmsFaultLog_OldSeq(); /* first start with this format: go on counting */
    }
    (void)memset(flt_pend, 0, sizeof(flt_pend));
    (void)memset(flt_open, 0, sizeof(flt_open));
    flt_resumeEndS = nowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    flt_viewSeq = 0u;
    BmsFaultLog_Resume();
}

void BmsFaultLog_Step(uint32_t risen, uint32_t cleared, const FaultSample *reading, uint64_t epoch, uint32_t nowS,
                      bool mayWrite, uint32_t cycleCount)
{
    uint32_t tracked;
    uint32_t rising;
    uint32_t again;

    flt_clockSet = (epoch != 0u);
    risen &= BMS_FAULT_MASK_LOG;

    /* Token bucket: one write permit per refill interval, up to the burst. */
    while ((flt_tokens < BMS_FAULT_LOG_BURST) && (BmsFaultLog_TimeReached(nowS, flt_refillAtS) == true))
    {
        flt_tokens++;
        flt_refillAtS += BMS_FAULT_LOG_REFILL_S;
    }
    if (flt_tokens >= BMS_FAULT_LOG_BURST)
    {
        flt_refillAtS = nowS + BMS_FAULT_LOG_REFILL_S;
    }

    /* A fault in both masks was seen by one step: if it was active before, it cleared first and
     * rose again; if not, it rose and has cleared already. */
    tracked = BmsFaultLog_Tracked();
    again = BmsFaultLog_Resumed(risen); /* first seen since the reset: not a new one */
    BmsFaultLog_ResumeExpire(nowS);
    BmsFaultLog_Clear(cleared & tracked, nowS);
    rising = risen & ~(tracked & ~cleared) & ~again; /* one still active is in its record already */
    if (rising != 0u)
    {
        BmsFaultLog_Rise(rising, reading, nowS, cycleCount);
        BmsFaultLog_Clear(rising & cleared & ~tracked, nowS);
    }

    if (flt_inStartup == true)
    {
        BmsFaultLog_DropCleared(); /* a transient: never logged */
        if (BmsFaultLog_TimeReached(nowS, flt_startupEndS) == false)
        {
            return;
        }
        flt_inStartup = false;
    }

    if ((mayWrite == false) || (flt_held == true))
    {
        return;
    }
    if (BmsFaultLog_CommitClear(epoch, nowS) == true)
    {
        return; /* one write a step */
    }
    if (epoch == 0u)
    {
        return; /* no real time, no record */
    }
    if ((flt_pending != 0u) && (flt_tokens != 0u) && (flt_lastSeq < (UINT32_MAX - 1u)) &&
        (BmsFaultLog_TimeReached(nowS, flt_nextAtS) == true))
    {
        BmsFaultLog_Commit(epoch, nowS);
    }
}

void BmsFaultLog_SaveNow(uint64_t epoch, uint32_t nowS)
{
    uint8_t tries;

    if ((flt_inStartup == true) || (epoch == 0u))
    {
        return;
    }

    flt_held = false; /* a read-out ends with the reset */
    for (tries = 0u; tries < (uint8_t)(FLT_OPEN + FLT_PENDING); tries++)
    {
        if (BmsFaultLog_CommitClear(epoch, nowS) == true)
        {
            continue;
        }
        if ((flt_pending == 0u) || (flt_tokens == 0u) || (flt_lastSeq >= (UINT32_MAX - 1u)))
        {
            break;
        }
        BmsFaultLog_Commit(epoch, nowS);
    }
}

/** @brief A record as readers get it: clear time 0 if there is none, crc over bytes 0..45. */
static const BmsFaultLog_Record *BmsFaultLog_Out(const BmsFaultLog_Record *rec)
{
    BmsFaultLog_Record *out = &flt_read;

    *out = *rec;
    if ((out->clearEpoch == UINT32_MAX) || (BmsCrc16(BmsFaultLog_ClearBytes(out), FLT_CLEAR_CRC_LEN) != out->clearCrc))
    {
        out->clearEpoch = 0u;
    }
    out->clearCrc = 0u;
    out->crc = BmsCrc16(out, FLT_CRC_BYTES);
    return out;
}

const BmsFaultLog_Record *BmsFaultLog_Read(uint16_t age)
{
    uint16_t slot = BmsFaultLog_Prev(flt_head);
    uint16_t seen = 0u;
    uint16_t step;
    uint32_t below;

    /* A record can be written between two reads. Ages keep counting from the same one, or the
     * reader would get a record twice; age 0 starts again at the newest. */
    if ((age == 0u) || (flt_viewSeq == 0u))
    {
        flt_viewSeq = flt_lastSeq;
    }
    below = flt_viewSeq + 1u;

    /* Walk back from the newest: valid records come in falling sequence order. */
    for (step = 0u; (step < BMS_FAULT_LOG_DEPTH) && (age < BMS_FAULT_LOG_DEPTH); step++)
    {
        const BmsFaultLog_Record *rec = BmsFaultLog_Slot(slot);

        if ((BmsFaultLog_IsValid(rec) == true) && (rec->seq < below))
        {
            if (seen == age)
            {
                flt_held = true;
                return BmsFaultLog_Out(rec);
            }
            seen++;
            below = rec->seq;
        }
        slot = BmsFaultLog_Prev(slot);
    }

    return NULL;
}

void BmsFaultLog_Release(void)
{
    flt_held = false;
}

void BmsFaultLog_ResetView(void)
{
    flt_viewSeq = flt_lastSeq;
}

void BmsFaultLog_GetSummary(BmsFaultLog_Summary *out)
{
    uint32_t pending = 0u;
    bool wait = (flt_pending != 0u);
    bool waitClock = wait && (flt_clockSet == false);
    uint8_t idx;

    if (out == NULL)
    {
        return;
    }

    for (idx = 0u; idx < flt_pending; idx++)
    {
        pending |= FLT_BIT(flt_pend[idx].fault);
    }

    out->lastSeq = flt_lastSeq;
    out->pendingFaults = pending;
    out->writeFailures = flt_writeFailures;
    out->lostTotal = flt_lost;
    out->stored = flt_stored;
    out->tokens = flt_tokens;
    out->status = (uint8_t)(flt_status | (waitClock ? BMS_FAULT_LOG_ST_WAIT_CLOCK : 0u));
    out->state = flt_inStartup ? (uint8_t)BMS_FAULT_LOG_STARTUP
                 : waitClock   ? (uint8_t)BMS_FAULT_LOG_WAIT_CLOCK
                 : wait        ? (uint8_t)BMS_FAULT_LOG_WAIT_SLOT
                               : (uint8_t)BMS_FAULT_LOG_IDLE;
}
