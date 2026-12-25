/**
 * @file  bms_fault_log.c
 * @brief Fault log state machine over a ten-page flash ring (BLE task only).
 *
 * See bms_fault_log.h for the states. RAM: two 96-byte records (rise/clear snapshots,
 * also the staging buffer for the one-time copy of old NVOCMP records) and a few
 * counters. Reads come straight from memory-mapped flash.
 */
#include "bms_fault_log.h"

#include <string.h>

#include "ti/common/nv/nvintf.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

#include <ti/common/nv/nvocmp.h>
#include "bms_crc.h"
#include "bms_flash.h"
#include "bms_nv_layout.h"
#include "1_Init/bms_version.h"

/*============================================================================*/
/*                                 LAYOUT                                     */
/*============================================================================*/

#define FLT_REC_BYTES      (sizeof(BmsFaultLog_Record))
#define FLT_PER_PAGE       (BMS_FLASH_PAGE / FLT_REC_BYTES)
#define FLT_NONE           (0xFFu)
#define FLT_CRC_BYTES      (offsetof(BmsFaultLog_Record, crc))
#define FLT_FORMAT(f)      ((uint8_t)((f) >> 4))
#define FLT_V1_CRC_BYTES   (offsetof(BmsFaultLog_V1Record, crc))
#define FLT_V1_VERSION     (1u)
#define FLT_V1_DEPTH       (100u) /* NVOCMP app items, firmware 0.6.2 .. 0.6.31 */
#define FLT_V1_LEGACY_44   (44u)  /* BLE customer items, slot = seq % 44        */
#define FLT_V1_LEGACY_32   (32u)  /* BLE customer items up to 0.6.1, seq % 32   */

_Static_assert(FLT_REC_BYTES == 96u, "record is 96 bytes (6 x 16 on BLE)");
_Static_assert(offsetof(BmsFaultLog_Record, cellMv) == 16u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, ntcDc) == 48u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, currentCa) == 60u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, safety) == 70u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, format) == 77u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, cycleCount) == 80u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, crc) == 94u, "record layout");
_Static_assert(sizeof(BmsFaultLog_V1Record) == 48u, "old record is 48 bytes");
_Static_assert(offsetof(BmsFaultLog_V1Record, version) == 44u, "old record layout");
_Static_assert(FLT_PER_PAGE * BMS_FLASH_LOG_PAGES == BMS_FAULT_LOG_DEPTH, "ring slots");
_Static_assert(FLT_PER_PAGE * (BMS_FLASH_LOG_PAGES - 1u) == BMS_FAULT_LOG_MIN_KEPT, "kept after an erase");
_Static_assert(BMS_FAULT_LOG_DEPTH < FLT_NONE, "slot and age fit uint8_t");
_Static_assert((BMS_NV_FAULT_LOG_LAST - BMS_NV_FAULT_LOG_FIRST + 1) == FLT_V1_LEGACY_32, "slots 0..31");
_Static_assert((BMS_NV_FAULT_LOG_LAST - BMS_NV_FAULT_LOG_FIRST + 1) +
                   (BMS_NV_FAULT_LOG_EXT_LAST - BMS_NV_FAULT_LOG_EXT_FIRST + 1) == FLT_V1_LEGACY_44,
               "one NV item per slot");
_Static_assert(BMS_FAULT_LOG_BOOT_TOKENS <= BMS_FAULT_LOG_BURST, "token bucket");

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

#define FLT_SLOT_RISE      (0u)
#define FLT_SLOT_CLEAR     (1u)
#define FLT_SLOT_COUNT     (2u)

static BmsFaultLog_Record BmsFaultLog_stPend[FLT_SLOT_COUNT]; /* [0] occurred, [1] cleared (and boot copy buffer) */
static uint32_t           BmsFaultLog_u32LastSeq;
static uint32_t           BmsFaultLog_au32CaptureS[FLT_SLOT_COUNT];
static uint32_t           BmsFaultLog_u32RefillAtS;
static uint32_t           BmsFaultLog_au32NextAtS[FLT_SLOT_COUNT]; /* per-slot write spacing */
static uint32_t           BmsFaultLog_u32StartupEndS;
static uint16_t           BmsFaultLog_u16WriteFailures;
static uint16_t           BmsFaultLog_u16MergedTotal;
static uint8_t            BmsFaultLog_au8State[FLT_SLOT_COUNT];
static bool               BmsFaultLog_bInStartup;
static uint8_t            BmsFaultLog_u8Head;      /* next slot to write                 */
static uint8_t            BmsFaultLog_u8Stored;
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

static uint32_t BmsFaultLog_SlotOffset(uint8_t u8Slot)
{
    return ((uint32_t)(u8Slot / FLT_PER_PAGE) * BMS_FLASH_PAGE) + ((uint32_t)(u8Slot % FLT_PER_PAGE) * FLT_REC_BYTES);
}

static const BmsFaultLog_Record *BmsFaultLog_Slot(uint8_t u8Slot)
{
    return (const BmsFaultLog_Record *)(const void *)BmsFlash_LogPtr(BmsFaultLog_SlotOffset(u8Slot));
}

static uint8_t BmsFaultLog_Next(uint8_t u8Slot)
{
    return (uint8_t)((u8Slot + 1u) % BMS_FAULT_LOG_DEPTH);
}

static uint8_t BmsFaultLog_Prev(uint8_t u8Slot)
{
    return (uint8_t)((u8Slot + BMS_FAULT_LOG_DEPTH - 1u) % BMS_FAULT_LOG_DEPTH);
}

/** @brief A slot holds a complete record of a known format. */
static bool BmsFaultLog_IsValid(const BmsFaultLog_Record *pstRec)
{
    uint8_t u8Format = FLT_FORMAT(pstRec->format);

    return (pstRec->seq != 0u) && (pstRec->seq != UINT32_MAX) &&
           ((u8Format == BMS_FAULT_LOG_FORMAT_V1) || (u8Format == BMS_FAULT_LOG_FORMAT_FULL) ||
            (u8Format == BMS_FAULT_LOG_FORMAT_CLEARED)) &&
           (BmsCrc16(pstRec, FLT_CRC_BYTES) == pstRec->crc);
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
 * @brief Store BmsFaultLog_stPend (seq, format set) in the next free slot and verify.
 *
 * At a page start a page that is not blank holds the oldest records: it is erased.
 * A non-blank slot inside a page is the remains of an interrupted write: skipped.
 */
static bool BmsFaultLog_Append(BmsFaultLog_Record *pstRec)
{
    uint8_t u8Tries;
    uint8_t u8Slot;
    uint8_t u8Idx;

    pstRec->crc = BmsCrc16(pstRec, FLT_CRC_BYTES);

    for (u8Tries = 0u; u8Tries < BMS_FAULT_LOG_DEPTH; u8Tries++)
    {
        u8Slot = BmsFaultLog_u8Head;

        if (((u8Slot % FLT_PER_PAGE) == 0u) &&
            (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u8Slot), BMS_FLASH_PAGE) == false))
        {
            uint8_t u8Lost = 0u;

            for (u8Idx = u8Slot; u8Idx < (uint8_t)(u8Slot + FLT_PER_PAGE); u8Idx++)
            {
                u8Lost += (BmsFaultLog_IsValid(BmsFaultLog_Slot(u8Idx)) == true) ? 1u : 0u;
            }
            if (BmsFlash_LogErase(BmsFaultLog_SlotOffset(u8Slot)) == false)
            {
                return false; /* retried at the same page next time */
            }
            BmsFaultLog_u8Stored = (BmsFaultLog_u8Stored > u8Lost) ? (uint8_t)(BmsFaultLog_u8Stored - u8Lost) : 0u;
        }

        BmsFaultLog_u8Head = BmsFaultLog_Next(u8Slot);

        if (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u8Slot), FLT_REC_BYTES) == false)
        {
            continue; /* torn remains: skip */
        }

        if (BmsFlash_LogProgram(BmsFaultLog_SlotOffset(u8Slot), pstRec, FLT_REC_BYTES) == false)
        {
            return false; /* the slot is spent; the retry goes to the next one */
        }

        BmsFaultLog_u32LastSeq = pstRec->seq;
        if (BmsFaultLog_u8Stored < BMS_FAULT_LOG_DEPTH)
        {
            BmsFaultLog_u8Stored++;
        }
        return true;
    }

    return false;
}

bool BmsFaultLog_NeedsErase(void)
{
    uint8_t u8Slot = BmsFaultLog_u8Head;
    uint8_t u8Tries;

    for (u8Tries = 0u; u8Tries < BMS_FAULT_LOG_DEPTH; u8Tries++)
    {
        if (((u8Slot % FLT_PER_PAGE) == 0u) &&
            (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u8Slot), BMS_FLASH_PAGE) == false))
        {
            return true;
        }
        if (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u8Slot), FLT_REC_BYTES) == true)
        {
            return false;
        }
        u8Slot = BmsFaultLog_Next(u8Slot);
    }

    return false;
}

/*============================================================================*/
/*                     ONE-TIME COPY OF OLD NVOCMP RECORDS                     */
/*============================================================================*/

static NVINTF_itemID_t BmsFaultLog_V1ItemId(uint8_t u8Slot)
{
    NVINTF_itemID_t stId = { .systemID = NVINTF_SYSID_APP, .itemID = 1u, .subID = u8Slot };
    return stId;
}

static osalSnvId_t BmsFaultLog_V1SnvId(uint8_t u8Slot)
{
    if (u8Slot < FLT_V1_LEGACY_32)
    {
        return (osalSnvId_t)((uint32_t)BMS_NV_FAULT_LOG_FIRST + u8Slot);
    }
    return (osalSnvId_t)((uint32_t)BMS_NV_FAULT_LOG_EXT_FIRST + (u8Slot - FLT_V1_LEGACY_32));
}

/** @brief The old record read into the first 48 bytes of BmsFaultLog_stPend[0] is valid. */
static const BmsFaultLog_V1Record *BmsFaultLog_V1Buf(void)
{
    return (const BmsFaultLog_V1Record *)(const void *)&BmsFaultLog_stPend[0];
}

static bool BmsFaultLog_V1Valid(void)
{
    const BmsFaultLog_V1Record *pstV1 = BmsFaultLog_V1Buf();

    return (pstV1->seq != 0u) && (pstV1->version == FLT_V1_VERSION) &&
           (BmsCrc16(pstV1, FLT_V1_CRC_BYTES) == pstV1->crc);
}

/** @brief Read old record @p u32Seq into BmsFaultLog_stPend from any of its three homes. */
static bool BmsFaultLog_V1Find(const NVINTF_nvFuncts_t *pstNv, uint32_t u32Seq)
{
    static const uint8_t au8Depths[2] = { FLT_V1_LEGACY_44, FLT_V1_LEGACY_32 };
    uint8_t u8Idx;
    uint8_t u8Rc;

    u8Rc = pstNv->readItem(BmsFaultLog_V1ItemId((uint8_t)(u32Seq % FLT_V1_DEPTH)), 0u,
                           (uint16_t)sizeof(BmsFaultLog_V1Record), &BmsFaultLog_stPend[0]);
    if ((u8Rc == SUCCESS) && (BmsFaultLog_V1Valid() == true) && (BmsFaultLog_V1Buf()->seq == u32Seq))
    {
        return true;
    }

    for (u8Idx = 0u; u8Idx < (uint8_t)sizeof(au8Depths); u8Idx++)
    {
        u8Rc = osal_snv_read(BmsFaultLog_V1SnvId((uint8_t)(u32Seq % au8Depths[u8Idx])),
                             (osalSnvLen_t)sizeof(BmsFaultLog_V1Record), &BmsFaultLog_stPend[0]);
        if ((u8Rc == SUCCESS) && (BmsFaultLog_V1Valid() == true) && (BmsFaultLog_V1Buf()->seq == u32Seq))
        {
            return true;
        }
    }
    return false;
}

/** @brief Newest old-record sequence in NVOCMP (0 if none). */
static uint32_t BmsFaultLog_V1Newest(const NVINTF_nvFuncts_t *pstNv)
{
    uint32_t u32Newest = 0u;
    uint8_t  u8Slot;
    uint8_t  u8Rc;

    for (u8Slot = 0u; u8Slot < FLT_V1_DEPTH; u8Slot++)
    {
        u8Rc = pstNv->readItem(BmsFaultLog_V1ItemId(u8Slot), 0u, (uint16_t)sizeof(BmsFaultLog_V1Record),
                               &BmsFaultLog_stPend[0]);
        if ((u8Rc == SUCCESS) && (BmsFaultLog_V1Valid() == true) && (BmsFaultLog_V1Buf()->seq > u32Newest))
        {
            u32Newest = BmsFaultLog_V1Buf()->seq;
        }
        else if ((u8Rc != SUCCESS) && (u8Rc != NVINTF_NOTFOUND))
        {
            BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_READ_ERROR;
        }

        if (u8Slot >= FLT_V1_LEGACY_44)
        {
            continue;
        }

        u8Rc = osal_snv_read(BmsFaultLog_V1SnvId(u8Slot), (osalSnvLen_t)sizeof(BmsFaultLog_V1Record),
                             &BmsFaultLog_stPend[0]);
        if ((u8Rc == SUCCESS) && (BmsFaultLog_V1Valid() == true) && (BmsFaultLog_V1Buf()->seq > u32Newest))
        {
            u32Newest = BmsFaultLog_V1Buf()->seq;
        }
        else if ((u8Rc != SUCCESS) && (u8Rc != NVINTF_NOTFOUND))
        {
            BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_READ_ERROR;
        }
    }
    return u32Newest;
}

/**
 * @brief Copy old records newer than the ring's newest, oldest first (at most
 *        MIN_KEPT). Resumes after an interrupted copy; a no-op once a FULL record
 *        has been written (the ring is then newer than anything old).
 */
static void BmsFaultLog_CopyOld(const BmsFaultLog_Record *pstNewest)
{
    NVINTF_nvFuncts_t stNv;
    uint32_t          u32Newest;
    uint32_t          u32Seq;

    if ((pstNewest != NULL) && (FLT_FORMAT(pstNewest->format) >= BMS_FAULT_LOG_FORMAT_FULL))
    {
        return;
    }

    NVOCMP_loadApiPtrsMin(&stNv);
    if (stNv.readItem == NULL)
    {
        return;
    }

    u32Newest = BmsFaultLog_V1Newest(&stNv);
    u32Seq    = (u32Newest > BMS_FAULT_LOG_MIN_KEPT) ? (u32Newest - BMS_FAULT_LOG_MIN_KEPT + 1u) : 1u;
    if (u32Seq <= BmsFaultLog_u32LastSeq)
    {
        u32Seq = BmsFaultLog_u32LastSeq + 1u;
    }

    for (; (u32Newest != 0u) && (u32Seq <= u32Newest); u32Seq++)
    {
        if (BmsFaultLog_V1Find(&stNv, u32Seq) == false)
        {
            continue;
        }
        (void)memset((uint8_t *)&BmsFaultLog_stPend[0] + sizeof(BmsFaultLog_V1Record), 0xFF,
                     FLT_REC_BYTES - sizeof(BmsFaultLog_V1Record));
        BmsFaultLog_stPend[0].format = (uint8_t)(BMS_FAULT_LOG_FORMAT_V1 << 4);
        if (BmsFaultLog_Append(&BmsFaultLog_stPend[0]) == false)
        {
            BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_WRITE_ERROR;
            return; /* resumed at the next boot */
        }
    }
}

/*============================================================================*/
/*                              SNAPSHOT                                      */
/*============================================================================*/

/** @brief Pack current in 10 mA from CC3 in userA (currentUnit 1..4 = 0.1, 1, 10, 100 mA). */
static int16_t BmsFaultLog_CurrentCa(const BmsAfe_Reading *pstReading)
{
    int32_t s32Ca = pstReading->cc3Current;

    if (pstReading->currentMode == false)
    {
        return 0; /* voltage mode (no shunt): always log 0.00 A */
    }

    switch ((pstReading->currentsCycle != 0u) ? pstReading->currentUnit : 0u)
    {
        case 1u: s32Ca /= 100; break;
        case 2u: s32Ca /= 10; break;
        case 3u: break;
        case 4u: s32Ca *= 10; break;
        default: return BMS_FAULT_LOG_NO_CURRENT;
    }

    if (s32Ca > INT16_MAX)
    {
        s32Ca = INT16_MAX;
    }
    if (s32Ca <= BMS_FAULT_LOG_NO_CURRENT)
    {
        s32Ca = BMS_FAULT_LOG_NO_CURRENT + 1;
    }
    return (int16_t)s32Ca;
}

/** @brief IDLE -> capture: snapshot as the fault rose or cleared, in BmsFaultLog_stPend[u8Slot]. */
static void BmsFaultLog_Capture(uint8_t u8Slot, uint32_t u32Edges, const BmsAfe_Reading *pstReading,
                                uint32_t u32NowS, uint8_t u8Periph, uint8_t u8Format, uint32_t u32CycleCount)
{
    BmsFaultLog_Record *pstRec = &BmsFaultLog_stPend[u8Slot];
    uint8_t             u8Ch;
    uint8_t             u8Flags = 0u;
    uint32_t            u32Stack;

    (void)memset(pstRec, 0, sizeof(*pstRec));
    pstRec->newFaults                = u32Edges;
    pstRec->periphFaults             = u8Periph;
    pstRec->currentCa                = BMS_FAULT_LOG_NO_CURRENT;
    pstRec->cycleCount               = u32CycleCount;
    BmsFaultLog_au32CaptureS[u8Slot] = u32NowS;

    if (pstReading != NULL)
    {
        u32Stack = pstReading->packMv / 10u;

        for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
        {
            int16_t s16Mv = pstReading->channelMv[u8Ch];

            pstRec->cellMv[u8Ch] = ((pstReading->cellMap & (1u << u8Ch)) == 0u) ? BMS_FAULT_LOG_NO_CELL
                                   : (s16Mv > 0)                                ? (uint16_t)s16Mv
                                                                                : 0u;
        }
        if (pstReading->ntcMeasured == true)
        {
            (void)memcpy(pstRec->ntcDc, pstReading->ntcDc, sizeof(pstRec->ntcDc));
            u8Flags |= BMS_FAULT_LOG_F_NTC;
        }

        pstRec->activeFaults  = pstReading->activeAfeFaults;
        pstRec->currentCa     = BmsFaultLog_CurrentCa(pstReading);
        pstRec->stack10mV     = (uint16_t)((u32Stack > 0xFFFFu) ? 0xFFFFu : u32Stack);
        pstRec->batteryStatus = pstReading->batteryStatus;
        pstRec->alarmStatus   = pstReading->alarmStatus;
        pstRec->dieTempDc     = pstReading->dieTempDc;
        pstRec->safety[0]     = pstReading->safety[1];
        pstRec->safety[1]     = pstReading->safety[3];
        pstRec->safety[2]     = pstReading->safety[5];
        pstRec->afeState      = pstReading->state;
        pstRec->lastError     = pstReading->lastError;
        u8Flags |= (uint8_t)(BMS_FAULT_LOG_F_MEASURED | ((pstReading->reg2Live & 3u) << BMS_FAULT_LOG_F_REG2_SHIFT));
    }
    else
    {
        (void)memset(pstRec->cellMv, 0xFF, sizeof(pstRec->cellMv));
        pstRec->afeState  = BmsAfe_EngineState(); /* why there is no reading */
        pstRec->lastError = BmsAfe_LastError();
    }

    pstRec->format = (uint8_t)((u8Format << 4) | u8Flags);
}

/** @brief WAIT_SLOT -> write: stamp the real time the event happened, append, verify. */
static void BmsFaultLog_Commit(uint8_t u8Slot, uint64_t u64Epoch, uint32_t u32NowS)
{
    BmsFaultLog_Record *pstRec = &BmsFaultLog_stPend[u8Slot];
    uint64_t            u64Ago = (uint64_t)(u32NowS - BmsFaultLog_au32CaptureS[u8Slot]);
    uint64_t            u64At  = (u64Epoch > u64Ago) ? (u64Epoch - u64Ago) : u64Epoch;

    pstRec->seq   = BmsFaultLog_u32LastSeq + 1u;
    pstRec->epoch = (u64At > 0xFFFFFFFEull) ? 0xFFFFFFFEu : (uint32_t)u64At;

    BmsFaultLog_u8Tokens--; /* every attempt costs a token: bounded wear on failures */
    BmsFaultLog_au32NextAtS[u8Slot] = u32NowS + BMS_FAULT_LOG_SPACING_S;

    if (BmsFaultLog_Append(pstRec) == false)
    {
        BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_WRITE_ERROR;
        if (BmsFaultLog_u16WriteFailures < UINT16_MAX)
        {
            BmsFaultLog_u16WriteFailures++;
        }
        return; /* stays in WAIT_SLOT with the same snapshot */
    }

    BmsFaultLog_u8Status &= (uint8_t)~BMS_FAULT_LOG_ST_WRITE_ERROR;
    BmsFaultLog_au8State[u8Slot] = BMS_FAULT_LOG_IDLE;
}

static void BmsFaultLog_FeedSlot(uint8_t u8Slot, uint32_t u32Edges, const BmsAfe_Reading *pstReading,
                                 uint64_t u64Epoch, uint32_t u32NowS, uint8_t u8Periph, uint8_t u8Format,
                                 uint32_t u32CycleCount)
{
    if (BmsFaultLog_au8State[u8Slot] == BMS_FAULT_LOG_IDLE)
    {
        if (u32Edges == 0u)
        {
            return;
        }
        BmsFaultLog_Capture(u8Slot, u32Edges, pstReading, u32NowS, u8Periph, u8Format, u32CycleCount);
    }
    else if (u32Edges != 0u)
    {
        BmsFaultLog_stPend[u8Slot].newFaults |= u32Edges;
        if (BmsFaultLog_stPend[u8Slot].merged < UINT8_MAX)
        {
            BmsFaultLog_stPend[u8Slot].merged++;
        }
        if (BmsFaultLog_u16MergedTotal < UINT16_MAX)
        {
            BmsFaultLog_u16MergedTotal++;
        }
    }

    /* No real time, no record. */
    BmsFaultLog_au8State[u8Slot] = (u64Epoch == 0u) ? BMS_FAULT_LOG_WAIT_CLOCK : BMS_FAULT_LOG_WAIT_SLOT;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

void BmsFaultLog_Init(uint32_t u32NowS)
{
    const BmsFaultLog_Record *pstNewest = NULL;
    uint8_t                   u8Slot;

    BmsFaultLog_u32LastSeq       = 0u;
    BmsFaultLog_u8Stored         = 0u;
    BmsFaultLog_u8Status         = 0u;
    BmsFaultLog_u8Head           = 0u;
    BmsFaultLog_bHeld            = false;
    BmsFaultLog_u16WriteFailures = 0u;
    BmsFaultLog_u16MergedTotal   = 0u;
    BmsFaultLog_u8Tokens                = BMS_FAULT_LOG_BOOT_TOKENS;
    BmsFaultLog_u32RefillAtS            = u32NowS + BMS_FAULT_LOG_REFILL_S;
    BmsFaultLog_u32StartupEndS          = u32NowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    BmsFaultLog_au32NextAtS[0]          = BmsFaultLog_u32StartupEndS;
    BmsFaultLog_au32NextAtS[1]          = BmsFaultLog_u32StartupEndS;
    BmsFaultLog_au8State[0]             = BMS_FAULT_LOG_IDLE;
    BmsFaultLog_au8State[1]             = BMS_FAULT_LOG_IDLE;
    BmsFaultLog_bInStartup              = true;

    /* Newest valid record; the next write goes after it. */
    for (u8Slot = 0u; u8Slot < BMS_FAULT_LOG_DEPTH; u8Slot++)
    {
        const BmsFaultLog_Record *pstRec = BmsFaultLog_Slot(u8Slot);

        if (BmsFaultLog_IsValid(pstRec) == false)
        {
            continue;
        }
        BmsFaultLog_u8Stored++;
        if (pstRec->seq > BmsFaultLog_u32LastSeq)
        {
            BmsFaultLog_u32LastSeq = pstRec->seq;
            BmsFaultLog_u8Head     = BmsFaultLog_Next(u8Slot);
            pstNewest              = pstRec;
        }
    }

    BmsFaultLog_CopyOld(pstNewest);
    (void)memset(BmsFaultLog_stPend, 0, sizeof(BmsFaultLog_stPend));
}

void BmsFaultLog_StepWithClear(uint32_t u32Risen, uint32_t u32Cleared, const BmsAfe_Reading *pstReading,
                               uint64_t u64Epoch, uint32_t u32NowS, uint8_t u8Periph, bool bMayWrite,
                               uint32_t u32CycleCount)
{
    bool bWait0;
    bool bWait1;
    bool bReady0;
    bool bReady1;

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

    if (BmsFaultLog_bInStartup == true)
    {
        if (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32StartupEndS) == false)
        {
            return; /* edges during the first 60 s are dropped */
        }
        BmsFaultLog_bInStartup = false;
    }

    BmsFaultLog_FeedSlot(FLT_SLOT_RISE, u32Risen, pstReading, u64Epoch, u32NowS, u8Periph,
                         BMS_FAULT_LOG_FORMAT_FULL, u32CycleCount);
    BmsFaultLog_FeedSlot(FLT_SLOT_CLEAR, u32Cleared, pstReading, u64Epoch, u32NowS, u8Periph,
                         BMS_FAULT_LOG_FORMAT_CLEARED, u32CycleCount);

    if ((bMayWrite == false) || (BmsFaultLog_bHeld == true) || (BmsFaultLog_u8Tokens == 0u) ||
        (BmsFaultLog_u32LastSeq >= (UINT32_MAX - 1u)))
    {
        return;
    }

    bWait0  = (BmsFaultLog_au8State[FLT_SLOT_RISE] == BMS_FAULT_LOG_WAIT_SLOT);
    bWait1  = (BmsFaultLog_au8State[FLT_SLOT_CLEAR] == BMS_FAULT_LOG_WAIT_SLOT);
    bReady0 = bWait0 && BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_au32NextAtS[FLT_SLOT_RISE]);
    bReady1 = bWait1 && BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_au32NextAtS[FLT_SLOT_CLEAR]);

    if ((bReady0 == false) && (bReady1 == false))
    {
        return;
    }

    /* Flush the chronologically earlier event first so seq numbers stay ordered. */
    if ((bReady0 == true) && (bWait1 == true) &&
        ((int32_t)(BmsFaultLog_au32CaptureS[FLT_SLOT_CLEAR] - BmsFaultLog_au32CaptureS[FLT_SLOT_RISE]) < 0))
    {
        if (bReady1 == true)
        {
            BmsFaultLog_Commit(FLT_SLOT_CLEAR, u64Epoch, u32NowS);
        }
        return;
    }
    if ((bReady1 == true) && (bWait0 == true) &&
        ((int32_t)(BmsFaultLog_au32CaptureS[FLT_SLOT_RISE] - BmsFaultLog_au32CaptureS[FLT_SLOT_CLEAR]) <= 0))
    {
        if (bReady0 == true)
        {
            BmsFaultLog_Commit(FLT_SLOT_RISE, u64Epoch, u32NowS);
        }
        return;
    }

    BmsFaultLog_Commit(bReady0 ? FLT_SLOT_RISE : FLT_SLOT_CLEAR, u64Epoch, u32NowS);
}

void BmsFaultLog_Step(uint32_t u32Risen, const BmsAfe_Reading *pstReading, uint64_t u64Epoch, uint32_t u32NowS,
                      uint8_t u8Periph, bool bMayWrite)
{
    BmsFaultLog_StepWithClear(u32Risen, 0u, pstReading, u64Epoch, u32NowS, u8Periph, bMayWrite, 0u);
}

const BmsFaultLog_Record *BmsFaultLog_Read(uint8_t u8Age)
{
    uint8_t  u8Slot = BmsFaultLog_Prev(BmsFaultLog_u8Head);
    uint8_t  u8Seen = 0u;
    uint8_t  u8Step;
    uint32_t u32Below = BmsFaultLog_u32LastSeq + 1u;

    /* Walk back from the newest: valid records come in falling sequence order. */
    for (u8Step = 0u; (u8Step < BMS_FAULT_LOG_DEPTH) && (u8Age < BMS_FAULT_LOG_DEPTH); u8Step++)
    {
        const BmsFaultLog_Record *pstRec = BmsFaultLog_Slot(u8Slot);

        if ((BmsFaultLog_IsValid(pstRec) == true) && (pstRec->seq < u32Below))
        {
            if (u8Seen == u8Age)
            {
                BmsFaultLog_bHeld = true;
                return pstRec;
            }
            u8Seen++;
            u32Below = pstRec->seq;
        }
        u8Slot = BmsFaultLog_Prev(u8Slot);
    }

    return NULL;
}

void BmsFaultLog_Release(void)
{
    BmsFaultLog_bHeld = false;
}

void BmsFaultLog_GetSummary(BmsFaultLog_Summary *pstOut)
{
    bool     bWaitClock;
    bool     bWaitSlot;
    uint32_t u32Pending = 0u;

    if (pstOut == NULL)
    {
        return;
    }

    bWaitClock = (BmsFaultLog_au8State[FLT_SLOT_RISE] == BMS_FAULT_LOG_WAIT_CLOCK) ||
                 (BmsFaultLog_au8State[FLT_SLOT_CLEAR] == BMS_FAULT_LOG_WAIT_CLOCK);
    bWaitSlot  = (BmsFaultLog_au8State[FLT_SLOT_RISE] == BMS_FAULT_LOG_WAIT_SLOT) ||
                 (BmsFaultLog_au8State[FLT_SLOT_CLEAR] == BMS_FAULT_LOG_WAIT_SLOT);

    if (BmsFaultLog_au8State[FLT_SLOT_RISE] != BMS_FAULT_LOG_IDLE)
    {
        u32Pending |= BmsFaultLog_stPend[FLT_SLOT_RISE].newFaults;
    }
    if (BmsFaultLog_au8State[FLT_SLOT_CLEAR] != BMS_FAULT_LOG_IDLE)
    {
        u32Pending |= BmsFaultLog_stPend[FLT_SLOT_CLEAR].newFaults;
    }

    pstOut->lastSeq       = BmsFaultLog_u32LastSeq;
    pstOut->pendingFaults = u32Pending;
    pstOut->writeFailures = BmsFaultLog_u16WriteFailures;
    pstOut->mergedTotal   = BmsFaultLog_u16MergedTotal;
    pstOut->stored        = BmsFaultLog_u8Stored;
    pstOut->tokens        = BmsFaultLog_u8Tokens;
    pstOut->status        = (uint8_t)(BmsFaultLog_u8Status | (bWaitClock ? BMS_FAULT_LOG_ST_WAIT_CLOCK : 0u));
    pstOut->state         = BmsFaultLog_bInStartup ? (uint8_t)BMS_FAULT_LOG_STARTUP
                            : bWaitClock           ? (uint8_t)BMS_FAULT_LOG_WAIT_CLOCK
                            : bWaitSlot            ? (uint8_t)BMS_FAULT_LOG_WAIT_SLOT
                                                   : (uint8_t)BMS_FAULT_LOG_IDLE;
}
