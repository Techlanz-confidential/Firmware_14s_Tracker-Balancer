/**
 * @file  bms_fault_log.c
 * @brief Fault log state machine over a ten-page flash ring (BLE task only).
 *
 * See bms_fault_log.h for the states. RAM: fourteen waiting 48-byte records, one read-out copy,
 * the list of records whose faults are still active, and a few counters.
 */
#include "bms_fault_log.h"

#include <string.h>

#include "bms_crc.h"
#include "bms_flash.h"

/*============================================================================*/
/*                                 LAYOUT                                     */
/*============================================================================*/

#define FLT_REC_BYTES      (sizeof(BmsFaultLog_Record))
#define FLT_PER_PAGE       (BMS_FLASH_PAGE / FLT_REC_BYTES)
#define FLT_CRC_BYTES      (offsetof(BmsFaultLog_Record, crc))
#define FLT_CLEAR_OFFSET   (offsetof(BmsFaultLog_Record, clearEpoch))
#define FLT_CLEAR_BYTES    (FLT_CRC_BYTES - FLT_CLEAR_OFFSET)
#define FLT_CLEAR_CRC_LEN  (offsetof(BmsFaultLog_Record, clearCrc) - FLT_CLEAR_OFFSET)
#define FLT_BIT(u8Fault)   (1u << (u8Fault))
#define FLT_BITS           (14u) /* bits 0..13 of the fault map can be in BMS_FAULT_MASK_LOG */
#define FLT_PENDING        (14u) /* snapshots waiting for the clock, a token or a read-out   */
#define FLT_OPEN           (11u) /* written records of active faults: one per loggable fault */

/* The 96-byte records of firmware up to 0.6.55, in the same pages: only their sequence is used. */
#define FLT_OLD_BYTES      (96u)
#define FLT_OLD_FORMAT_AT  (77u)
#define FLT_OLD_CRC_AT     (94u)
#define FLT_OLD_EVENT      (4u)  /* its crc covers bytes 0..83 */
#define FLT_OLD_EVENT_LEN  (84u)

_Static_assert(FLT_REC_BYTES == 48u, "record is 48 bytes (3 x 16 on BLE)");
_Static_assert(offsetof(BmsFaultLog_Record, cycle) == 8u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, fault) == 10u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, info) == 11u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, snap) == 12u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, clearEpoch) == 40u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, clearCrc) == 44u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, crc) == 46u, "record layout");
_Static_assert(FLT_PER_PAGE * BMS_FLASH_LOG_PAGES == BMS_FAULT_LOG_DEPTH, "ring slots");
_Static_assert(FLT_PER_PAGE * (BMS_FLASH_LOG_PAGES - 1u) == BMS_FAULT_LOG_MIN_KEPT, "kept after an erase");
_Static_assert((BMS_FAULT_MASK_LOG >> FLT_BITS) == 0u, "loggable faults are bits 0..13");
_Static_assert(BMS_FAULT_LOG_BOOT_TOKENS <= BMS_FAULT_LOG_BURST, "token bucket");

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

/** @brief A captured record that is not in flash yet. */
typedef struct
{
    BmsFaultLog_Record stRec;
    uint32_t           u32RiseS;  /* uptime when it rose     */
    uint32_t           u32ClearS; /* uptime when it cleared  */
    bool               bActive;
} BmsFaultLog_Pending;

/** @brief A record in flash whose clear time is not written yet (u32Seq 0: unused). */
typedef struct
{
    uint32_t u32Seq;
    uint32_t u32ClearS;
    uint16_t u16Slot;
    uint8_t  u8Fault;
    bool     bActive;  /* false: write the clear time                              */
    bool     bResume;  /* from before the reset, not seen active again so far      */
    bool     bUnknown; /* cleared at a time nobody saw: "clear not recorded"       */
} BmsFaultLog_OpenRec;

static BmsFaultLog_Pending BmsFaultLog_astPend[FLT_PENDING]; /* oldest first */
static BmsFaultLog_OpenRec BmsFaultLog_astOpen[FLT_OPEN];
static BmsFaultLog_Record  BmsFaultLog_stRead;     /* what BmsFaultLog_Read hands out    */
static uint32_t           BmsFaultLog_u32LastSeq;
static uint32_t           BmsFaultLog_u32RefillAtS;
static uint32_t           BmsFaultLog_u32NextAtS;  /* write spacing                      */
static uint32_t           BmsFaultLog_u32StartupEndS;
static uint32_t           BmsFaultLog_u32ResumeEndS; /* open records of before the reset: still active? */
static uint32_t           BmsFaultLog_u32ViewSeq;    /* what age 0 is during a read-out (0: the newest) */
static uint16_t           BmsFaultLog_u16WriteFailures;
static uint16_t           BmsFaultLog_u16Lost;       /* faults that found no free snapshot */
static uint8_t            BmsFaultLog_u8Pending;   /* records waiting in astPend         */
static bool               BmsFaultLog_bClockSet;
static bool               BmsFaultLog_bInStartup;
static uint16_t           BmsFaultLog_u16Head;     /* next slot to write                 */
static uint16_t           BmsFaultLog_u16Stored;
static uint8_t            BmsFaultLog_u8Tokens;
static uint8_t            BmsFaultLog_u8Status;
static bool               BmsFaultLog_bHeld;

/*============================================================================*/
/*                              RING HELPERS                                  */
/*============================================================================*/

static bool BmsFaultLog_TimeReached(uint32_t u32NowS, uint32_t u32WhenS)
{
    return ((int32_t)(u32NowS - u32WhenS) >= 0);
}

static uint32_t BmsFaultLog_SlotOffset(uint16_t u16Slot)
{
    return ((uint32_t)(u16Slot / FLT_PER_PAGE) * BMS_FLASH_PAGE) + ((uint32_t)(u16Slot % FLT_PER_PAGE) * FLT_REC_BYTES);
}

static const BmsFaultLog_Record *BmsFaultLog_Slot(uint16_t u16Slot)
{
    return (const BmsFaultLog_Record *)(const void *)BmsFlash_LogPtr(BmsFaultLog_SlotOffset(u16Slot));
}

static uint16_t BmsFaultLog_Next(uint16_t u16Slot)
{
    return (uint16_t)((u16Slot + 1u) % BMS_FAULT_LOG_DEPTH);
}

static uint16_t BmsFaultLog_Prev(uint16_t u16Slot)
{
    return (uint16_t)((u16Slot + BMS_FAULT_LOG_DEPTH - 1u) % BMS_FAULT_LOG_DEPTH);
}

/** @brief The clear-time bytes (40..45) of a record. */
static uint8_t *BmsFaultLog_ClearBytes(BmsFaultLog_Record *pstRec)
{
    return (uint8_t *)pstRec + FLT_CLEAR_OFFSET;
}

/** @brief A slot holds a complete record of this format. */
static bool BmsFaultLog_IsValid(const BmsFaultLog_Record *pstRec)
{
    return (pstRec->seq != 0u) && (pstRec->seq != UINT32_MAX) &&
           ((pstRec->info >> 4) == BMS_FAULT_LOG_FORMAT) && (pstRec->fault < FLT_BITS) &&
           ((BMS_FAULT_MASK_LOG & FLT_BIT(pstRec->fault)) != 0u) &&
           (BmsCrc16(pstRec, FLT_CLEAR_OFFSET) == pstRec->crc);
}

/** @brief Every byte of @p u32Len from @p u32Offset reads 0xFF. */
static bool BmsFaultLog_IsBlank(uint32_t u32Offset, uint32_t u32Len)
{
    const uint8_t *pu8 = BmsFlash_LogPtr(u32Offset);
    uint32_t       u32Idx;

    for (u32Idx = 0u; u32Idx < u32Len; u32Idx++)
    {
        if (pu8[u32Idx] != 0xFFu)
        {
            return false;
        }
    }
    return true;
}

/**
 * @brief Store @p pstRec (seq set) in the next free slot and verify.
 *
 * At a page start a page that is not blank holds the oldest records, or those of older firmware: it is erased.
 * A non-blank slot inside a page is the remains of an interrupted write: skipped.
 */
static bool BmsFaultLog_Append(BmsFaultLog_Record *pstRec)
{
    uint16_t u16Tries;
    uint16_t u16Slot;
    uint16_t u16Idx;

    pstRec->crc = BmsCrc16(pstRec, FLT_CLEAR_OFFSET);

    for (u16Tries = 0u; u16Tries < BMS_FAULT_LOG_DEPTH; u16Tries++)
    {
        u16Slot = BmsFaultLog_u16Head;

        if (((u16Slot % FLT_PER_PAGE) == 0u) &&
            (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u16Slot), BMS_FLASH_PAGE) == false))
        {
            uint16_t u16Lost = 0u;

            for (u16Idx = u16Slot; u16Idx < (uint16_t)(u16Slot + FLT_PER_PAGE); u16Idx++)
            {
                u16Lost += (BmsFaultLog_IsValid(BmsFaultLog_Slot(u16Idx)) == true) ? 1u : 0u;
            }
            if (BmsFlash_LogErase(BmsFaultLog_SlotOffset(u16Slot)) == false)
            {
                return false; /* retried at the same page next time */
            }
            BmsFaultLog_u16Stored = (BmsFaultLog_u16Stored > u16Lost) ? (uint16_t)(BmsFaultLog_u16Stored - u16Lost) : 0u;
        }

        BmsFaultLog_u16Head = BmsFaultLog_Next(u16Slot);

        if (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u16Slot), FLT_REC_BYTES) == false)
        {
            continue; /* torn remains: skip */
        }

        if (BmsFlash_LogProgram(BmsFaultLog_SlotOffset(u16Slot), pstRec, FLT_REC_BYTES) == false)
        {
            return false; /* the slot is spent; the retry goes to the next one */
        }

        BmsFaultLog_u32LastSeq = pstRec->seq;
        if (BmsFaultLog_u16Stored < BMS_FAULT_LOG_DEPTH)
        {
            BmsFaultLog_u16Stored++;
        }
        return true;
    }

    return false;
}

bool BmsFaultLog_NeedsErase(void)
{
    uint16_t u16Slot = BmsFaultLog_u16Head;
    uint16_t u16Tries;

    for (u16Tries = 0u; u16Tries < BMS_FAULT_LOG_DEPTH; u16Tries++)
    {
        if (((u16Slot % FLT_PER_PAGE) == 0u) &&
            (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u16Slot), BMS_FLASH_PAGE) == false))
        {
            return true;
        }
        if (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u16Slot), FLT_REC_BYTES) == true)
        {
            return false;
        }
        u16Slot = BmsFaultLog_Next(u16Slot);
    }

    return false;
}

/** @brief Highest sequence number of the records older firmware left in the ring (0: none). */
static uint32_t BmsFaultLog_OldSeq(void)
{
    uint32_t u32Newest = 0u;
    uint32_t u32Page;
    uint32_t u32At;

    for (u32Page = 0u; u32Page < BMS_FLASH_LOG_PAGES; u32Page++)
    {
        for (u32At = 0u; (u32At + FLT_OLD_BYTES) <= BMS_FLASH_PAGE; u32At += FLT_OLD_BYTES)
        {
            const uint8_t *pu8 = BmsFlash_LogPtr((u32Page * BMS_FLASH_PAGE) + u32At);
            uint8_t        u8Format = (uint8_t)(pu8[FLT_OLD_FORMAT_AT] >> 4);
            uint32_t       u32Seq;
            uint16_t       u16Crc;

            (void)memcpy(&u32Seq, pu8, sizeof(u32Seq));
            (void)memcpy(&u16Crc, &pu8[FLT_OLD_CRC_AT], sizeof(u16Crc));
            if ((u8Format >= 1u) && (u8Format <= FLT_OLD_EVENT) && (u32Seq != UINT32_MAX) && (u32Seq > u32Newest) &&
                (BmsCrc16(pu8, (u8Format == FLT_OLD_EVENT) ? FLT_OLD_EVENT_LEN : FLT_OLD_CRC_AT) == u16Crc))
            {
                u32Newest = u32Seq;
            }
        }
    }
    return u32Newest;
}

/*============================================================================*/
/*                              SNAPSHOT                                      */
/*============================================================================*/

BmsFaultLog_Snap BmsFaultLog_SnapOf(uint8_t u8Fault)
{
    switch (FLT_BIT(u8Fault & 31u))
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
static int32_t BmsFaultLog_CurrentMa(const BmsAfe_Reading *pstReading)
{
    if ((pstReading->currentMode == false) || (pstReading->currentsCycle == 0u))
    {
        return BMS_FAULT_LOG_NO_CURRENT;
    }

    switch (pstReading->currentUnit)
    {
        case 1u: return (int32_t)pstReading->cc3Current / 10;
        case 2u: return (int32_t)pstReading->cc3Current;
        case 3u: return (int32_t)pstReading->cc3Current * 10;
        case 4u: return (int32_t)pstReading->cc3Current * 100;
        default: return BMS_FAULT_LOG_NO_CURRENT;
    }
}

/** @brief The record of fault @p u8Fault as it rises, with the readings that belong to it. */
static void BmsFaultLog_Capture(BmsFaultLog_Record *pstRec, uint8_t u8Fault, const BmsAfe_Reading *pstReading,
                                uint32_t u32CycleCount)
{
    uint8_t u8State = BMS_FAULT_LOG_NO_STATE;
    uint8_t u8Cell  = 0u;
    uint8_t u8Idx;

    (void)memset(pstRec, 0, sizeof(*pstRec));
    pstRec->fault = u8Fault;
    pstRec->cycle = (uint16_t)((u32CycleCount > UINT16_MAX) ? UINT16_MAX : u32CycleCount);
    if (pstReading != NULL)
    {
        u8State = (pstReading->storageActive == true) ? 12u : pstReading->model.batteryState;
    }
    pstRec->info = (uint8_t)((BMS_FAULT_LOG_FORMAT << 4) | (u8State & 0x0Fu));

    switch (BmsFaultLog_SnapOf(u8Fault))
    {
        case BMS_FAULT_SNAP_CURRENT:
            pstRec->snap.currentMa = (pstReading != NULL) ? BmsFaultLog_CurrentMa(pstReading) : BMS_FAULT_LOG_NO_CURRENT;
            break;

        case BMS_FAULT_SNAP_TEMP:
            for (u8Idx = 0u; u8Idx < BMS_AFE_NTC_COUNT; u8Idx++)
            {
                pstRec->snap.ntcDc[u8Idx] = ((pstReading != NULL) && (pstReading->ntcMeasured == true))
                                                ? pstReading->ntcDc[u8Idx] : BMS_FAULT_LOG_NO_TEMP;
            }
            break;

        case BMS_FAULT_SNAP_AFE:
            pstRec->snap.afeDc = (pstReading != NULL) ? pstReading->dieTempDc : BMS_FAULT_LOG_NO_TEMP;
            break;

        case BMS_FAULT_SNAP_VOLTAGE:
        default:
            (void)memset(pstRec->snap.cellMv, 0xFF, sizeof(pstRec->snap.cellMv));
            for (u8Idx = 0u; (pstReading != NULL) && (u8Idx < BMS_AFE_CHANNELS) && (u8Cell < BMS_FAULT_LOG_CELLS); u8Idx++)
            {
                if ((pstReading->cellMap & (1u << u8Idx)) != 0u) /* the pack's cells only, in order */
                {
                    pstRec->snap.cellMv[u8Cell] = (pstReading->channelMv[u8Idx] > 0) ? (uint16_t)pstReading->channelMv[u8Idx]
                                                                                     : 0u;
                    u8Cell++;
                }
            }
            break;
    }
}

/** @brief Unix seconds of an event at uptime @p u32AtS. */
static uint32_t BmsFaultLog_EpochAt(uint32_t u32AtS, uint64_t u64Epoch, uint32_t u32NowS)
{
    uint64_t u64Ago = (uint64_t)(u32NowS - u32AtS);
    uint64_t u64At  = (u64Epoch > u64Ago) ? (u64Epoch - u64Ago) : u64Epoch;

    return (u64At > 0xFFFFFFFEull) ? 0xFFFFFFFEu : (uint32_t)u64At;
}

/** @brief Fill in the clear time (0: it cleared, but nobody saw when) and its CRC. */
static void BmsFaultLog_SealClear(BmsFaultLog_Record *pstRec, uint32_t u32ClearEpoch)
{
    pstRec->clearEpoch = ((u32ClearEpoch != 0u) && (u32ClearEpoch < pstRec->epoch)) ? pstRec->epoch : u32ClearEpoch;
    pstRec->clearCrc   = BmsCrc16(BmsFaultLog_ClearBytes(pstRec), FLT_CLEAR_CRC_LEN);
}

static void BmsFaultLog_CountFailure(void)
{
    BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_WRITE_ERROR;
    if (BmsFaultLog_u16WriteFailures < UINT16_MAX)
    {
        BmsFaultLog_u16WriteFailures++;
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
    uint32_t u32Seen  = 0u;
    uint32_t u32Below = BmsFaultLog_u32LastSeq + 1u;
    uint16_t u16Slot  = BmsFaultLog_Prev(BmsFaultLog_u16Head);
    uint8_t  u8Used   = 0u;
    uint16_t u16Step;

    for (u16Step = 0u; (u16Step < BMS_FAULT_LOG_DEPTH) && (u32Seen != BMS_FAULT_MASK_LOG); u16Step++)
    {
        const BmsFaultLog_Record *pstRec = BmsFaultLog_Slot(u16Slot);

        if ((BmsFaultLog_IsValid(pstRec) == true) && (pstRec->seq < u32Below))
        {
            if (((u32Seen & FLT_BIT(pstRec->fault)) == 0u) && (u8Used < FLT_OPEN) &&
                (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u16Slot) + (uint32_t)FLT_CLEAR_OFFSET,
                                     FLT_CLEAR_BYTES) == true))
            {
                BmsFaultLog_astOpen[u8Used].u32Seq  = pstRec->seq;
                BmsFaultLog_astOpen[u8Used].u8Fault = pstRec->fault;
                BmsFaultLog_astOpen[u8Used].u16Slot = u16Slot;
                BmsFaultLog_astOpen[u8Used].bActive = true;
                BmsFaultLog_astOpen[u8Used].bResume = true;
                u8Used++;
            }
            u32Seen |= FLT_BIT(pstRec->fault);
            u32Below = pstRec->seq;
        }
        u16Slot = BmsFaultLog_Prev(u16Slot);
    }
}

/** @brief Of @p u32Risen, those that go on from before the reset: they are active again. */
static uint32_t BmsFaultLog_Resumed(uint32_t u32Risen)
{
    uint32_t u32Bits = 0u;
    uint8_t  u8Idx;

    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        BmsFaultLog_OpenRec *pstOpen = &BmsFaultLog_astOpen[u8Idx];

        if ((pstOpen->bResume == true) && ((u32Risen & FLT_BIT(pstOpen->u8Fault)) != 0u))
        {
            pstOpen->bResume = false;
            u32Bits |= FLT_BIT(pstOpen->u8Fault);
        }
    }
    return u32Bits;
}

/**
 * @brief The AFE has been measuring long enough: what did not come back ended while the board was
 *        off. Close it without a clear time, so that the next fault of its kind gets a new record.
 */
static void BmsFaultLog_ResumeExpire(uint32_t u32NowS)
{
    uint8_t u8Idx;

    if (BmsAfe_EngineState() != (uint8_t)BMS_AFE_ST_RUN)
    {
        BmsFaultLog_u32ResumeEndS = u32NowS + BMS_FAULT_LOG_STARTUP_DELAY_S; /* nothing can be seen yet */
        return;
    }
    if (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32ResumeEndS) == false)
    {
        return;
    }
    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        BmsFaultLog_OpenRec *pstOpen = &BmsFaultLog_astOpen[u8Idx];

        if (pstOpen->bResume == true)
        {
            pstOpen->bResume  = false;
            pstOpen->bActive  = false;
            pstOpen->bUnknown = true;
        }
    }
}

/** @brief Faults in a record that has not cleared yet. */
static uint32_t BmsFaultLog_Tracked(void)
{
    uint32_t u32Bits = 0u;
    uint8_t  u8Idx;

    for (u8Idx = 0u; u8Idx < BmsFaultLog_u8Pending; u8Idx++)
    {
        u32Bits |= BmsFaultLog_astPend[u8Idx].bActive ? FLT_BIT(BmsFaultLog_astPend[u8Idx].stRec.fault) : 0u;
    }
    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        u32Bits |= BmsFaultLog_astOpen[u8Idx].bActive ? FLT_BIT(BmsFaultLog_astOpen[u8Idx].u8Fault) : 0u;
    }
    return u32Bits;
}

/** @brief New faults: a record for each. */
static void BmsFaultLog_Rise(uint32_t u32Edges, const BmsAfe_Reading *pstReading, uint32_t u32NowS,
                             uint32_t u32CycleCount)
{
    uint8_t u8Fault;

    for (u8Fault = 0u; u8Fault < FLT_BITS; u8Fault++)
    {
        BmsFaultLog_Pending *pstPend = &BmsFaultLog_astPend[BmsFaultLog_u8Pending];

        if ((u32Edges & FLT_BIT(u8Fault)) == 0u)
        {
            continue;
        }
        if (BmsFaultLog_u8Pending == FLT_PENDING)
        {
            if (BmsFaultLog_u16Lost < UINT16_MAX)
            {
                BmsFaultLog_u16Lost++;
            }
            continue;
        }
        BmsFaultLog_u8Pending++;
        BmsFaultLog_Capture(&pstPend->stRec, u8Fault, pstReading, u32CycleCount);
        pstPend->bActive  = true;
        pstPend->u32RiseS = u32NowS;
    }
}

/** @brief Faults that ended. */
static void BmsFaultLog_Clear(uint32_t u32Edges, uint32_t u32NowS)
{
    uint8_t u8Idx;

    for (u8Idx = 0u; u8Idx < BmsFaultLog_u8Pending; u8Idx++)
    {
        BmsFaultLog_Pending *pstPend = &BmsFaultLog_astPend[u8Idx];

        if ((pstPend->bActive == true) && ((u32Edges & FLT_BIT(pstPend->stRec.fault)) != 0u))
        {
            pstPend->bActive   = false;
            pstPend->u32ClearS = u32NowS;
        }
    }
    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        BmsFaultLog_OpenRec *pstOpen = &BmsFaultLog_astOpen[u8Idx];

        if ((pstOpen->bActive == true) && ((u32Edges & FLT_BIT(pstOpen->u8Fault)) != 0u))
        {
            pstOpen->bActive   = false;
            pstOpen->bResume   = false;
            pstOpen->u32ClearS = u32NowS;
        }
    }
}

/** @brief Take waiting record @p u8Idx out of the queue. */
static void BmsFaultLog_Remove(uint8_t u8Idx)
{
    BmsFaultLog_u8Pending--;
    for (; u8Idx < BmsFaultLog_u8Pending; u8Idx++)
    {
        BmsFaultLog_astPend[u8Idx] = BmsFaultLog_astPend[u8Idx + 1u];
    }
}

/** @brief STARTUP: forget the waiting records whose fault is gone. */
static void BmsFaultLog_DropCleared(void)
{
    uint8_t u8Idx = 0u;

    while (u8Idx < BmsFaultLog_u8Pending)
    {
        if (BmsFaultLog_astPend[u8Idx].bActive == false)
        {
            BmsFaultLog_Remove(u8Idx);
        }
        else
        {
            u8Idx++;
        }
    }
}

/*============================================================================*/
/*                              FLASH WRITES                                  */
/*============================================================================*/

/** @brief Remember a written record whose fault is still active (the oldest makes room). */
static void BmsFaultLog_Track(uint16_t u16Slot, const BmsFaultLog_Record *pstRec)
{
    BmsFaultLog_OpenRec *pstUse = &BmsFaultLog_astOpen[0];
    uint8_t              u8Idx;

    for (u8Idx = 1u; u8Idx < FLT_OPEN; u8Idx++)
    {
        if (BmsFaultLog_astOpen[u8Idx].u32Seq < pstUse->u32Seq) /* unused (0) or older */
        {
            pstUse = &BmsFaultLog_astOpen[u8Idx];
        }
    }
    (void)memset(pstUse, 0, sizeof(*pstUse));
    pstUse->u32Seq  = pstRec->seq;
    pstUse->u16Slot = u16Slot;
    pstUse->u8Fault = pstRec->fault;
    pstUse->bActive = true;
}

/**
 * @brief Program one clear time into its record. Each record gets it at most once and without
 *        an erase, so it needs no token.
 *
 * @return true if a record was closed (at most one a step).
 */
static bool BmsFaultLog_CommitClear(uint64_t u64Epoch, uint32_t u32NowS)
{
    uint8_t u8Idx;

    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        BmsFaultLog_OpenRec      *pstOpen = &BmsFaultLog_astOpen[u8Idx];
        const BmsFaultLog_Record *pstRec  = BmsFaultLog_Slot(pstOpen->u16Slot);
        uint32_t                  u32At   = BmsFaultLog_SlotOffset(pstOpen->u16Slot) + (uint32_t)FLT_CLEAR_OFFSET;

        if ((pstOpen->u32Seq == 0u) || (pstOpen->bActive == true) ||
            ((u64Epoch == 0u) && (pstOpen->bUnknown == false)))
        {
            continue;
        }

        /* The ring may have come round and erased it. */
        if ((BmsFaultLog_IsValid(pstRec) == true) && (pstRec->seq == pstOpen->u32Seq) &&
            (BmsFaultLog_IsBlank(u32At, FLT_CLEAR_BYTES) == true))
        {
            BmsFaultLog_stRead = *pstRec; /* no read-out is in progress (bHeld) */
            BmsFaultLog_SealClear(&BmsFaultLog_stRead,
                                  pstOpen->bUnknown ? 0u
                                                    : BmsFaultLog_EpochAt(pstOpen->u32ClearS, u64Epoch, u32NowS));
            if (BmsFlash_LogProgram(u32At, BmsFaultLog_ClearBytes(&BmsFaultLog_stRead), FLT_CLEAR_BYTES) == false)
            {
                BmsFaultLog_CountFailure(); /* the bytes are spent: "clear not recorded" */
            }
        }
        pstOpen->u32Seq = 0u;
        return true;
    }
    return false;
}

/** @brief WAIT_SLOT -> write the oldest waiting record: stamp the real times, append, verify. */
static void BmsFaultLog_Commit(uint64_t u64Epoch, uint32_t u32NowS)
{
    BmsFaultLog_Pending *pstPend = &BmsFaultLog_astPend[0];
    BmsFaultLog_Record  *pstRec  = &pstPend->stRec;

    pstRec->seq   = BmsFaultLog_u32LastSeq + 1u;
    pstRec->epoch = BmsFaultLog_EpochAt(pstPend->u32RiseS, u64Epoch, u32NowS);
    if (pstPend->bActive == false)
    {
        BmsFaultLog_SealClear(pstRec, BmsFaultLog_EpochAt(pstPend->u32ClearS, u64Epoch, u32NowS));
    }
    else
    {
        (void)memset(BmsFaultLog_ClearBytes(pstRec), 0xFF, FLT_CLEAR_BYTES);
    }

    BmsFaultLog_u8Tokens--; /* every attempt costs a token: bounded wear on failures */
    BmsFaultLog_u32NextAtS = u32NowS + BMS_FAULT_LOG_SPACING_S;

    if (BmsFaultLog_Append(pstRec) == false)
    {
        BmsFaultLog_CountFailure();
        return; /* stays in WAIT_SLOT with the same snapshot */
    }

    BmsFaultLog_u8Status &= (uint8_t)~BMS_FAULT_LOG_ST_WRITE_ERROR;
    if (pstPend->bActive == true)
    {
        BmsFaultLog_Track(BmsFaultLog_Prev(BmsFaultLog_u16Head), pstRec);
    }
    BmsFaultLog_Remove(0u);
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

void BmsFaultLog_Init(uint32_t u32NowS)
{
    uint16_t u16Slot;

    BmsFaultLog_u32LastSeq       = 0u;
    BmsFaultLog_u16Stored        = 0u;
    BmsFaultLog_u8Status         = 0u;
    BmsFaultLog_u16Head          = 0u;
    BmsFaultLog_bHeld            = false;
    BmsFaultLog_u16WriteFailures = 0u;
    BmsFaultLog_u16Lost          = 0u;
    BmsFaultLog_u8Tokens         = BMS_FAULT_LOG_BOOT_TOKENS;
    BmsFaultLog_u32RefillAtS     = u32NowS + BMS_FAULT_LOG_REFILL_S;
    BmsFaultLog_u32StartupEndS   = u32NowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    BmsFaultLog_u32NextAtS       = BmsFaultLog_u32StartupEndS;
    BmsFaultLog_bInStartup       = true;
    BmsFaultLog_bClockSet        = false;
    BmsFaultLog_u8Pending        = 0u;

    /* Newest valid record; the next write goes after it. */
    for (u16Slot = 0u; u16Slot < BMS_FAULT_LOG_DEPTH; u16Slot++)
    {
        const BmsFaultLog_Record *pstRec = BmsFaultLog_Slot(u16Slot);

        if (BmsFaultLog_IsValid(pstRec) == false)
        {
            continue;
        }
        BmsFaultLog_u16Stored++;
        if (pstRec->seq > BmsFaultLog_u32LastSeq)
        {
            BmsFaultLog_u32LastSeq = pstRec->seq;
            BmsFaultLog_u16Head    = BmsFaultLog_Next(u16Slot);
        }
    }

    if (BmsFaultLog_u32LastSeq == 0u)
    {
        BmsFaultLog_u32LastSeq = BmsFaultLog_OldSeq(); /* first start with this format: go on counting */
    }
    (void)memset(BmsFaultLog_astPend, 0, sizeof(BmsFaultLog_astPend));
    (void)memset(BmsFaultLog_astOpen, 0, sizeof(BmsFaultLog_astOpen));
    BmsFaultLog_u32ResumeEndS = u32NowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    BmsFaultLog_u32ViewSeq    = 0u;
    BmsFaultLog_Resume();
}

void BmsFaultLog_Step(uint32_t u32Risen, uint32_t u32Cleared, const BmsAfe_Reading *pstReading, uint64_t u64Epoch,
                      uint32_t u32NowS, bool bMayWrite, uint32_t u32CycleCount)
{
    uint32_t u32Tracked;
    uint32_t u32New;
    uint32_t u32Again;

    BmsFaultLog_bClockSet = (u64Epoch != 0u);
    u32Risen &= BMS_FAULT_MASK_LOG;

    /* Token bucket: one write permit per refill interval, up to the burst. */
    while ((BmsFaultLog_u8Tokens < BMS_FAULT_LOG_BURST) &&
           (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32RefillAtS) == true))
    {
        BmsFaultLog_u8Tokens++;
        BmsFaultLog_u32RefillAtS += BMS_FAULT_LOG_REFILL_S;
    }
    if (BmsFaultLog_u8Tokens >= BMS_FAULT_LOG_BURST)
    {
        BmsFaultLog_u32RefillAtS = u32NowS + BMS_FAULT_LOG_REFILL_S;
    }

    /* A fault in both masks was seen by one step: if it was active before, it cleared first and
     * rose again; if not, it rose and has cleared already. */
    u32Tracked = BmsFaultLog_Tracked();
    u32Again   = BmsFaultLog_Resumed(u32Risen); /* first seen since the reset: not a new one */
    BmsFaultLog_ResumeExpire(u32NowS);
    BmsFaultLog_Clear(u32Cleared & u32Tracked, u32NowS);
    u32New = u32Risen & ~(u32Tracked & ~u32Cleared) & ~u32Again; /* one still active is in its record already */
    if (u32New != 0u)
    {
        BmsFaultLog_Rise(u32New, pstReading, u32NowS, u32CycleCount);
        BmsFaultLog_Clear(u32New & u32Cleared & ~u32Tracked, u32NowS);
    }

    if (BmsFaultLog_bInStartup == true)
    {
        BmsFaultLog_DropCleared(); /* a transient: never logged */
        if (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32StartupEndS) == false)
        {
            return;
        }
        BmsFaultLog_bInStartup = false;
    }

    if ((bMayWrite == false) || (BmsFaultLog_bHeld == true))
    {
        return;
    }
    if (BmsFaultLog_CommitClear(u64Epoch, u32NowS) == true)
    {
        return; /* one write a step */
    }
    if (u64Epoch == 0u)
    {
        return; /* no real time, no record */
    }
    if ((BmsFaultLog_u8Pending != 0u) && (BmsFaultLog_u8Tokens != 0u) &&
        (BmsFaultLog_u32LastSeq < (UINT32_MAX - 1u)) &&
        (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32NextAtS) == true))
    {
        BmsFaultLog_Commit(u64Epoch, u32NowS);
    }
}

void BmsFaultLog_SaveNow(uint64_t u64Epoch, uint32_t u32NowS)
{
    uint8_t u8Tries;

    if ((BmsFaultLog_bInStartup == true) || (u64Epoch == 0u))
    {
        return;
    }

    BmsFaultLog_bHeld = false; /* a read-out ends with the reset */
    for (u8Tries = 0u; u8Tries < (uint8_t)(FLT_OPEN + FLT_PENDING); u8Tries++)
    {
        if (BmsFaultLog_CommitClear(u64Epoch, u32NowS) == true)
        {
            continue;
        }
        if ((BmsFaultLog_u8Pending == 0u) || (BmsFaultLog_u8Tokens == 0u) ||
            (BmsFaultLog_u32LastSeq >= (UINT32_MAX - 1u)))
        {
            break;
        }
        BmsFaultLog_Commit(u64Epoch, u32NowS);
    }
}

/** @brief A record as readers get it: clear time 0 if there is none, crc over bytes 0..45. */
static const BmsFaultLog_Record *BmsFaultLog_Out(const BmsFaultLog_Record *pstRec)
{
    BmsFaultLog_Record *pstOut = &BmsFaultLog_stRead;

    *pstOut = *pstRec;
    if ((pstOut->clearEpoch == UINT32_MAX) ||
        (BmsCrc16(BmsFaultLog_ClearBytes(pstOut), FLT_CLEAR_CRC_LEN) != pstOut->clearCrc))
    {
        pstOut->clearEpoch = 0u;
    }
    pstOut->clearCrc = 0u;
    pstOut->crc      = BmsCrc16(pstOut, FLT_CRC_BYTES);
    return pstOut;
}

const BmsFaultLog_Record *BmsFaultLog_Read(uint16_t u16Age)
{
    uint16_t u16Slot = BmsFaultLog_Prev(BmsFaultLog_u16Head);
    uint16_t u16Seen = 0u;
    uint16_t u16Step;
    uint32_t u32Below;

    /* A record can be written between two reads. Ages keep counting from the same one, or the
     * reader would get a record twice; age 0 starts again at the newest. */
    if ((u16Age == 0u) || (BmsFaultLog_u32ViewSeq == 0u))
    {
        BmsFaultLog_u32ViewSeq = BmsFaultLog_u32LastSeq;
    }
    u32Below = BmsFaultLog_u32ViewSeq + 1u;

    /* Walk back from the newest: valid records come in falling sequence order. */
    for (u16Step = 0u; (u16Step < BMS_FAULT_LOG_DEPTH) && (u16Age < BMS_FAULT_LOG_DEPTH); u16Step++)
    {
        const BmsFaultLog_Record *pstRec = BmsFaultLog_Slot(u16Slot);

        if ((BmsFaultLog_IsValid(pstRec) == true) && (pstRec->seq < u32Below))
        {
            if (u16Seen == u16Age)
            {
                BmsFaultLog_bHeld = true;
                return BmsFaultLog_Out(pstRec);
            }
            u16Seen++;
            u32Below = pstRec->seq;
        }
        u16Slot = BmsFaultLog_Prev(u16Slot);
    }

    return NULL;
}

void BmsFaultLog_Release(void)
{
    BmsFaultLog_bHeld = false;
}

void BmsFaultLog_ResetView(void)
{
    BmsFaultLog_u32ViewSeq = BmsFaultLog_u32LastSeq;
}

void BmsFaultLog_GetSummary(BmsFaultLog_Summary *pstOut)
{
    uint32_t u32Pending = 0u;
    bool     bWait      = (BmsFaultLog_u8Pending != 0u);
    bool     bWaitClock = bWait && (BmsFaultLog_bClockSet == false);
    uint8_t  u8Idx;

    if (pstOut == NULL)
    {
        return;
    }

    for (u8Idx = 0u; u8Idx < BmsFaultLog_u8Pending; u8Idx++)
    {
        u32Pending |= FLT_BIT(BmsFaultLog_astPend[u8Idx].stRec.fault);
    }

    pstOut->lastSeq       = BmsFaultLog_u32LastSeq;
    pstOut->pendingFaults = u32Pending;
    pstOut->writeFailures = BmsFaultLog_u16WriteFailures;
    pstOut->lostTotal     = BmsFaultLog_u16Lost;
    pstOut->stored        = BmsFaultLog_u16Stored;
    pstOut->tokens        = BmsFaultLog_u8Tokens;
    pstOut->status        = (uint8_t)(BmsFaultLog_u8Status | (bWaitClock ? BMS_FAULT_LOG_ST_WAIT_CLOCK : 0u));
    pstOut->state         = BmsFaultLog_bInStartup ? (uint8_t)BMS_FAULT_LOG_STARTUP
                            : bWaitClock           ? (uint8_t)BMS_FAULT_LOG_WAIT_CLOCK
                            : bWait                ? (uint8_t)BMS_FAULT_LOG_WAIT_SLOT
                                                   : (uint8_t)BMS_FAULT_LOG_IDLE;
}
