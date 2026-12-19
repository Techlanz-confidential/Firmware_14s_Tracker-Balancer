/**
 * @file  bms_fault_log.c
 * @brief Fault log state machine over a five-page flash ring (BLE task only).
 *
 * See bms_fault_log.h for the states. RAM: one 80-byte record (the captured snapshot,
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

_Static_assert(FLT_REC_BYTES == 80u, "record is 80 bytes (5 x 16 on BLE)");
_Static_assert(offsetof(BmsFaultLog_Record, cellMv) == 16u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, ntcDc) == 48u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, currentCa) == 60u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, safety) == 70u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, format) == 77u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, crc) == 78u, "record layout");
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

static BmsFaultLog_Record BmsFaultLog_stPend;      /* captured snapshot / copy buffer   */
static uint32_t           BmsFaultLog_u32LastSeq;
static uint32_t           BmsFaultLog_u32CaptureS; /* uptime of the capture             */
static uint32_t           BmsFaultLog_u32RefillAtS;
static uint32_t           BmsFaultLog_u32NextAtS;  /* end of startup, then write spacing */
static uint16_t           BmsFaultLog_u16WriteFailures;
static uint16_t           BmsFaultLog_u16MergedTotal;
static uint8_t            BmsFaultLog_u8State;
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
           ((u8Format == BMS_FAULT_LOG_FORMAT_V1) || (u8Format == BMS_FAULT_LOG_FORMAT_FULL)) &&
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
static bool BmsFaultLog_Append(void)
{
    uint8_t u8Tries;
    uint8_t u8Slot;
    uint8_t u8Idx;

    BmsFaultLog_stPend.crc = BmsCrc16(&BmsFaultLog_stPend, FLT_CRC_BYTES);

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

        if (BmsFlash_LogProgram(BmsFaultLog_SlotOffset(u8Slot), &BmsFaultLog_stPend, FLT_REC_BYTES) == false)
        {
            return false; /* the slot is spent; the retry goes to the next one */
        }

        BmsFaultLog_u32LastSeq = BmsFaultLog_stPend.seq;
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

/** @brief The old record read into the first 48 bytes of BmsFaultLog_stPend is valid. */
static const BmsFaultLog_V1Record *BmsFaultLog_V1Buf(void)
{
    return (const BmsFaultLog_V1Record *)(const void *)&BmsFaultLog_stPend;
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
                           (uint16_t)sizeof(BmsFaultLog_V1Record), &BmsFaultLog_stPend);
    if ((u8Rc == SUCCESS) && (BmsFaultLog_V1Valid() == true) && (BmsFaultLog_V1Buf()->seq == u32Seq))
    {
        return true;
    }

    for (u8Idx = 0u; u8Idx < (uint8_t)sizeof(au8Depths); u8Idx++)
    {
        u8Rc = osal_snv_read(BmsFaultLog_V1SnvId((uint8_t)(u32Seq % au8Depths[u8Idx])),
                             (osalSnvLen_t)sizeof(BmsFaultLog_V1Record), &BmsFaultLog_stPend);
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
                               &BmsFaultLog_stPend);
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
                             &BmsFaultLog_stPend);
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

    if ((pstNewest != NULL) && (FLT_FORMAT(pstNewest->format) == BMS_FAULT_LOG_FORMAT_FULL))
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
        (void)memset((uint8_t *)&BmsFaultLog_stPend + sizeof(BmsFaultLog_V1Record), 0xFF,
                     FLT_REC_BYTES - sizeof(BmsFaultLog_V1Record));
        BmsFaultLog_stPend.format = (uint8_t)(BMS_FAULT_LOG_FORMAT_V1 << 4);
        if (BmsFaultLog_Append() == false)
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

/** @brief IDLE -> capture: the snapshot as the fault rose, in BmsFaultLog_stPend. */
static void BmsFaultLog_Capture(uint32_t u32Risen, const BmsAfe_Reading *pstReading, uint32_t u32NowS,
                                uint8_t u8Periph)
{
    uint8_t  u8Ch;
    uint8_t  u8Flags = 0u;
    uint32_t u32Stack;

    (void)memset(&BmsFaultLog_stPend, 0, sizeof(BmsFaultLog_stPend));
    BmsFaultLog_stPend.newFaults    = u32Risen;
    BmsFaultLog_stPend.periphFaults = u8Periph;
    BmsFaultLog_stPend.currentCa    = BMS_FAULT_LOG_NO_CURRENT;
    BmsFaultLog_u32CaptureS         = u32NowS;

    if (pstReading != NULL)
    {
        u32Stack = pstReading->stackMv / 10u;

        for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
        {
            int16_t s16Mv = pstReading->channelMv[u8Ch];

            BmsFaultLog_stPend.cellMv[u8Ch] = ((pstReading->cellMap & (1u << u8Ch)) == 0u) ? BMS_FAULT_LOG_NO_CELL
                                              : (s16Mv > 0)                                ? (uint16_t)s16Mv
                                                                                           : 0u;
        }
        if (pstReading->ntcMeasured == true)
        {
            (void)memcpy(BmsFaultLog_stPend.ntcDc, pstReading->ntcDc, sizeof(BmsFaultLog_stPend.ntcDc));
            u8Flags |= BMS_FAULT_LOG_F_NTC;
        }

        BmsFaultLog_stPend.activeFaults  = pstReading->activeAfeFaults;
        BmsFaultLog_stPend.currentCa     = BmsFaultLog_CurrentCa(pstReading);
        BmsFaultLog_stPend.stack10mV     = (uint16_t)((u32Stack > 0xFFFFu) ? 0xFFFFu : u32Stack);
        BmsFaultLog_stPend.batteryStatus = pstReading->batteryStatus;
        BmsFaultLog_stPend.alarmStatus   = pstReading->alarmStatus;
        BmsFaultLog_stPend.dieTempDc     = pstReading->dieTempDc;
        BmsFaultLog_stPend.safety[0]     = pstReading->safety[1];
        BmsFaultLog_stPend.safety[1]     = pstReading->safety[3];
        BmsFaultLog_stPend.safety[2]     = pstReading->safety[5];
        BmsFaultLog_stPend.afeState      = pstReading->state;
        BmsFaultLog_stPend.lastError     = pstReading->lastError;
        u8Flags |= (uint8_t)(BMS_FAULT_LOG_F_MEASURED | ((pstReading->reg2Live & 3u) << BMS_FAULT_LOG_F_REG2_SHIFT));
    }
    else
    {
        (void)memset(BmsFaultLog_stPend.cellMv, 0xFF, sizeof(BmsFaultLog_stPend.cellMv));
    }

    BmsFaultLog_stPend.format = (uint8_t)((BMS_FAULT_LOG_FORMAT_FULL << 4) | u8Flags);
}

/** @brief WAIT_SLOT -> write: stamp the real time the fault rose, append, verify. */
static void BmsFaultLog_Commit(uint64_t u64Epoch, uint32_t u32NowS)
{
    uint64_t u64Ago = (uint64_t)(u32NowS - BmsFaultLog_u32CaptureS);
    uint64_t u64At  = (u64Epoch > u64Ago) ? (u64Epoch - u64Ago) : u64Epoch;

    BmsFaultLog_stPend.seq   = BmsFaultLog_u32LastSeq + 1u;
    BmsFaultLog_stPend.epoch = (u64At > 0xFFFFFFFEull) ? 0xFFFFFFFEu : (uint32_t)u64At;

    BmsFaultLog_u8Tokens--; /* every attempt costs a token: bounded wear on failures */
    BmsFaultLog_u32NextAtS = u32NowS + BMS_FAULT_LOG_SPACING_S;

    if (BmsFaultLog_Append() == false)
    {
        BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_WRITE_ERROR;
        if (BmsFaultLog_u16WriteFailures < UINT16_MAX)
        {
            BmsFaultLog_u16WriteFailures++;
        }
        return; /* stays in WAIT_SLOT with the same snapshot */
    }

    BmsFaultLog_u8Status &= (uint8_t)~BMS_FAULT_LOG_ST_WRITE_ERROR;
    BmsFaultLog_u8State = BMS_FAULT_LOG_IDLE;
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
    BmsFaultLog_u8Tokens         = BMS_FAULT_LOG_BOOT_TOKENS;
    BmsFaultLog_u32RefillAtS     = u32NowS + BMS_FAULT_LOG_REFILL_S;
    BmsFaultLog_u32NextAtS       = u32NowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    BmsFaultLog_u8State          = BMS_FAULT_LOG_STARTUP;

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
    (void)memset(&BmsFaultLog_stPend, 0, sizeof(BmsFaultLog_stPend));
}

void BmsFaultLog_Step(uint32_t u32Risen, const BmsAfe_Reading *pstReading, uint64_t u64Epoch, uint32_t u32NowS,
                      uint8_t u8Periph, bool bMayWrite)
{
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

    switch (BmsFaultLog_u8State)
    {
        case BMS_FAULT_LOG_STARTUP:
            if (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32NextAtS) == false)
            {
                return; /* edges during the first 60 s are dropped */
            }
            BmsFaultLog_u8State = BMS_FAULT_LOG_IDLE;
            /* fall through */

        case BMS_FAULT_LOG_IDLE:
            if (u32Risen == 0u)
            {
                return;
            }
            BmsFaultLog_Capture(u32Risen, pstReading, u32NowS, u8Periph);
            BmsFaultLog_u8State = BMS_FAULT_LOG_WAIT_CLOCK;
            u32Risen            = 0u;
            /* fall through */

        case BMS_FAULT_LOG_WAIT_CLOCK:
        case BMS_FAULT_LOG_WAIT_SLOT:
        default:
            if (u32Risen != 0u)
            {
                BmsFaultLog_stPend.newFaults |= u32Risen;
                if (BmsFaultLog_stPend.merged < UINT8_MAX)
                {
                    BmsFaultLog_stPend.merged++;
                }
                if (BmsFaultLog_u16MergedTotal < UINT16_MAX)
                {
                    BmsFaultLog_u16MergedTotal++;
                }
            }

            /* No real time, no record. */
            BmsFaultLog_u8State = (u64Epoch == 0u) ? BMS_FAULT_LOG_WAIT_CLOCK : BMS_FAULT_LOG_WAIT_SLOT;

            if ((BmsFaultLog_u8State == BMS_FAULT_LOG_WAIT_SLOT) && (bMayWrite == true) &&
                (BmsFaultLog_bHeld == false) && (BmsFaultLog_u8Tokens > 0u) &&
                (BmsFaultLog_u32LastSeq < (UINT32_MAX - 1u)) &&
                (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32NextAtS) == true))
            {
                BmsFaultLog_Commit(u64Epoch, u32NowS);
            }
            break;
    }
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
    bool bPending = (BmsFaultLog_u8State == BMS_FAULT_LOG_WAIT_CLOCK) ||
                    (BmsFaultLog_u8State == BMS_FAULT_LOG_WAIT_SLOT);

    if (pstOut == NULL)
    {
        return;
    }

    pstOut->lastSeq       = BmsFaultLog_u32LastSeq;
    pstOut->pendingFaults = bPending ? BmsFaultLog_stPend.newFaults : 0u;
    pstOut->writeFailures = BmsFaultLog_u16WriteFailures;
    pstOut->mergedTotal   = BmsFaultLog_u16MergedTotal;
    pstOut->stored        = BmsFaultLog_u8Stored;
    pstOut->tokens        = BmsFaultLog_u8Tokens;
    pstOut->status        = (uint8_t)(BmsFaultLog_u8Status |
                                      ((BmsFaultLog_u8State == BMS_FAULT_LOG_WAIT_CLOCK) ? BMS_FAULT_LOG_ST_WAIT_CLOCK
                                                                                         : 0u));
    pstOut->state         = BmsFaultLog_u8State;
}

#if (ENABLE_DUMMY_FAULT_INJECTION == 1)
static uint32_t BmsFaultLog_DummyRand(uint32_t u32Salt)
{
    static uint32_t s_u32State = 0x6D2B79F5u;
    uint32_t        u32X = s_u32State ^ u32Salt ^ ((BmsFaultLog_u32LastSeq + 1u) * 0x9E3779B1u);

    if (u32X == 0u)
    {
        u32X = 0xA5A55A5Au;
    }
    u32X ^= u32X << 13;
    u32X ^= u32X >> 17;
    u32X ^= u32X << 5;
    s_u32State = u32X;
    return u32X;
}

uint8_t BmsFaultLog_InjectDummy(const BmsAfe_Reading *pstReading, uint64_t u64Epoch, uint32_t u32NowS,
                                uint8_t u8Periph)
{
    static const uint8_t au8FaultBits[] = { 0u, 1u, 2u, 3u, 8u, 9u, 10u, 11u, 12u, 13u, 28u, 31u };
    BmsFaultLog_Record   stSavedPend;
    bool                 bHasPending;
    BmsAfe_Reading       stSynth;
    uint32_t             u32Rng;
    uint32_t             u32Fault;
    uint8_t              u8Idx;
    uint8_t              u8Ch;
    uint8_t              u8Bit;
    uint64_t             u64Stamp;

    if ((BmsFaultLog_bHeld == true) || (BmsFaultLog_u32LastSeq >= (UINT32_MAX - 1u)))
    {
        return 1u;
    }

    bHasPending = (BmsFaultLog_u8State == BMS_FAULT_LOG_WAIT_CLOCK) ||
                  (BmsFaultLog_u8State == BMS_FAULT_LOG_WAIT_SLOT);
    if (bHasPending == true)
    {
        stSavedPend = BmsFaultLog_stPend;
    }

    if (pstReading != NULL)
    {
        stSynth = *pstReading;
    }
    else
    {
        (void)memset(&stSynth, 0, sizeof(stSynth));
        stSynth.cellMap       = 0xCFFFu; /* 14S default tap map */
        stSynth.stackMv       = 51800u;
        stSynth.state         = (uint8_t)BMS_AFE_ST_RUN;
        stSynth.batteryStatus = 0x0204u;
        stSynth.ntcMeasured   = true;
        stSynth.currentUnit   = 3u;
        stSynth.currentsCycle = 1u;
        stSynth.dieTempDc     = 280;
        for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
        {
            stSynth.channelMv[u8Ch] = ((stSynth.cellMap & (uint16_t)(1u << u8Ch)) != 0u) ? 3700 : 0;
        }
        for (u8Idx = 0u; u8Idx < BMS_AFE_NTC_COUNT; u8Idx++)
        {
            stSynth.ntcDc[u8Idx] = 260;
        }
    }

    u32Rng   = BmsFaultLog_DummyRand(u32NowS ^ (uint32_t)u8Periph);
    u8Bit    = au8FaultBits[u32Rng % (uint32_t)sizeof(au8FaultBits)];
    u32Fault = 1u << u8Bit;

    stSynth.activeAfeFaults = u32Fault;
    stSynth.safety[1]       = 0u;
    stSynth.safety[3]       = 0u;
    stSynth.safety[5]       = 0u;
    stSynth.ntcMeasured     = true;
    stSynth.currentUnit     = 3u;
    stSynth.currentsCycle   = (stSynth.currentsCycle != 0u) ? stSynth.currentsCycle : 1u;
    stSynth.cc3Current      = (int16_t)(((int32_t)(u32Rng % 7001u)) - 3500);

    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        if ((stSynth.cellMap & (uint16_t)(1u << u8Ch)) != 0u)
        {
            int16_t s16Delta = (int16_t)((((u32Rng >> (u8Ch & 15u)) & 0x1Fu) * 3) - 45);
            stSynth.channelMv[u8Ch] = (int16_t)(stSynth.channelMv[u8Ch] + s16Delta);
        }
    }

    u8Ch = (uint8_t)((u32Rng >> 8) % 14u);
    if (u8Bit == 0u) /* COV */
    {
        stSynth.safety[1]       |= 0x08u;
        stSynth.channelMv[u8Ch]  = (int16_t)(4280u + (u32Rng % 90u));
    }
    else if (u8Bit == 1u) /* CUV */
    {
        stSynth.safety[1]       |= 0x04u;
        stSynth.channelMv[u8Ch]  = (int16_t)(2550u + (u32Rng % 150u));
    }
    else if (u8Bit == 2u) /* OCC */
    {
        stSynth.safety[1]  |= 0x10u;
        stSynth.cc3Current  = (int16_t)(3550 + (int32_t)(u32Rng % 800u));
    }
    else if (u8Bit == 3u) /* OCD */
    {
        stSynth.safety[1]  |= 0x60u;
        stSynth.cc3Current  = (int16_t)(-(5000 + (int32_t)(u32Rng % 2000u)));
    }
    else if (u8Bit == 8u) /* AFE die OT */
    {
        stSynth.safety[3] |= 0x80u;
        stSynth.dieTempDc  = (int16_t)(820 + (u32Rng % 80u));
    }
    else if (u8Bit == 12u) /* TS protection */
    {
        stSynth.safety[3] |= 0x10u;
        stSynth.ntcDc[0]   = (int16_t)(610 + (u32Rng % 70u));
    }
    else if (u8Bit == 28u) /* PF */
    {
        stSynth.safety[5] |= 0x80u;
    }

    stSynth.dieTempDc = (int16_t)(stSynth.dieTempDc + (int16_t)((u32Rng >> 4) & 0x1Fu));
    for (u8Idx = 0u; u8Idx < BMS_AFE_NTC_COUNT; u8Idx++)
    {
        if ((u8Bit != 12u) || (u8Idx != 0u))
        {
            stSynth.ntcDc[u8Idx] = (int16_t)(220 + ((u32Rng >> (u8Idx * 4u)) & 0x3Fu) * 2);
        }
    }

    BmsFaultLog_Capture(u32Fault, &stSynth, u32NowS, u8Periph);
    u64Stamp = (u64Epoch != 0u) ? u64Epoch : (uint64_t)(1700000000ull + BmsFaultLog_u32LastSeq + 1u);
    BmsFaultLog_stPend.seq   = BmsFaultLog_u32LastSeq + 1u;
    BmsFaultLog_stPend.epoch = (u64Stamp > 0xFFFFFFFEull) ? 0xFFFFFFFEu : (uint32_t)u64Stamp;

    {
        bool bOk = BmsFaultLog_Append();

        if (bHasPending == true)
        {
            BmsFaultLog_stPend = stSavedPend;
        }
        else
        {
            (void)memset(&BmsFaultLog_stPend, 0, sizeof(BmsFaultLog_stPend));
        }

        if (bOk == false)
        {
            BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_WRITE_ERROR;
            if (BmsFaultLog_u16WriteFailures < UINT16_MAX)
            {
                BmsFaultLog_u16WriteFailures++;
            }
            return 2u;
        }
    }

    BmsFaultLog_u8Status &= (uint8_t)~BMS_FAULT_LOG_ST_WRITE_ERROR;
    return 0u;
}
#endif
