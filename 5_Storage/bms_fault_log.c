/**
 * @file  bms_fault_log.c
 * @brief Fault log state machine over a ten-page flash ring (BLE task only).
 *
 * See bms_fault_log.h for the states. RAM: eight waiting 96-byte records (the first is also the
 * staging buffer for the one-time copy of old NVOCMP records), one read-out copy, the list of
 * records whose faults are still active, and a few counters.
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
#define FLT_CLEAR_OFFSET   (offsetof(BmsFaultLog_Record, clearEpoch))
#define FLT_CLEAR_BYTES    (FLT_CRC_BYTES - FLT_CLEAR_OFFSET)
#define FLT_CLEAR_CRC_LEN  (offsetof(BmsFaultLog_Record, clearCrc) - FLT_CLEAR_OFFSET)
#define FLT_PENDING        (8u) /* snapshots waiting for the clock, a token or the link to end */
#define FLT_OPEN           (6u) /* written records whose faults are still active               */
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
_Static_assert(offsetof(BmsFaultLog_Record, clearEpoch) == 84u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, clearCrc) == 92u, "record layout");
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

/** @brief A captured record that is not in flash yet. */
typedef struct
{
    BmsFaultLog_Record stRec;
    uint32_t           u32Open;   /* its faults that are still active (0: all cleared) */
    uint32_t           u32RiseS;  /* uptime when the first one rose                    */
    uint32_t           u32ClearS; /* uptime when the last one cleared                  */
} BmsFaultLog_Pending;

/** @brief A record in flash whose clear time is not written yet (u32Seq 0: unused). */
typedef struct
{
    uint32_t u32Seq;
    uint32_t u32Open;   /* its faults that are still active; 0: write the clear time */
    uint32_t u32ClearS;
    uint16_t u16MaxMv;
    uint16_t u16MinMv;
    uint8_t  u8Slot;
    uint32_t u32Resume; /* faults from before the reset, not seen active again so far */
    bool     bUnknown;  /* cleared at a time nobody saw: "clear not recorded"         */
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
static uint16_t           BmsFaultLog_u16MergedTotal;
static uint8_t            BmsFaultLog_u8Pending;   /* records waiting in astPend         */
static bool               BmsFaultLog_bClockSet;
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

/** @brief The clear-time bytes (84..93) of a record. */
static uint8_t *BmsFaultLog_ClearBytes(BmsFaultLog_Record *pstRec)
{
    return (uint8_t *)pstRec + FLT_CLEAR_OFFSET;
}

/** @brief What the crc field covers: in an EVENT record not the clear time, written later. */
static uint16_t BmsFaultLog_Crc(const BmsFaultLog_Record *pstRec)
{
    return BmsCrc16(pstRec, (FLT_FORMAT(pstRec->format) == BMS_FAULT_LOG_FORMAT_EVENT) ? FLT_CLEAR_OFFSET
                                                                                       : FLT_CRC_BYTES);
}

/** @brief A slot holds a complete record of a known format. */
static bool BmsFaultLog_IsValid(const BmsFaultLog_Record *pstRec)
{
    uint8_t u8Format = FLT_FORMAT(pstRec->format);

    return (pstRec->seq != 0u) && (pstRec->seq != UINT32_MAX) &&
           ((u8Format == BMS_FAULT_LOG_FORMAT_V1) || (u8Format == BMS_FAULT_LOG_FORMAT_FULL) ||
            (u8Format == BMS_FAULT_LOG_FORMAT_CLEARED) || (u8Format == BMS_FAULT_LOG_FORMAT_EVENT)) &&
           (BmsFaultLog_Crc(pstRec) == pstRec->crc);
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
 * @brief Store @p pstRec (seq, format set) in the next free slot and verify.
 *
 * At a page start a page that is not blank holds the oldest records: it is erased.
 * A non-blank slot inside a page is the remains of an interrupted write: skipped.
 */
static bool BmsFaultLog_Append(BmsFaultLog_Record *pstRec)
{
    uint8_t u8Tries;
    uint8_t u8Slot;
    uint8_t u8Idx;

    pstRec->crc = BmsFaultLog_Crc(pstRec);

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

/** @brief The old record read into the first 48 bytes of the first pending record is valid. */
static const BmsFaultLog_V1Record *BmsFaultLog_V1Buf(void)
{
    return (const BmsFaultLog_V1Record *)(const void *)&BmsFaultLog_astPend[0].stRec;
}

static bool BmsFaultLog_V1Valid(void)
{
    const BmsFaultLog_V1Record *pstV1 = BmsFaultLog_V1Buf();

    return (pstV1->seq != 0u) && (pstV1->version == FLT_V1_VERSION) &&
           (BmsCrc16(pstV1, FLT_V1_CRC_BYTES) == pstV1->crc);
}

/** @brief Read old record @p u32Seq into the first pending record from any of its three homes. */
static bool BmsFaultLog_V1Find(const NVINTF_nvFuncts_t *pstNv, uint32_t u32Seq)
{
    static const uint8_t au8Depths[2] = { FLT_V1_LEGACY_44, FLT_V1_LEGACY_32 };
    uint8_t u8Idx;
    uint8_t u8Rc;

    u8Rc = pstNv->readItem(BmsFaultLog_V1ItemId((uint8_t)(u32Seq % FLT_V1_DEPTH)), 0u,
                           (uint16_t)sizeof(BmsFaultLog_V1Record), &BmsFaultLog_astPend[0].stRec);
    if ((u8Rc == SUCCESS) && (BmsFaultLog_V1Valid() == true) && (BmsFaultLog_V1Buf()->seq == u32Seq))
    {
        return true;
    }

    for (u8Idx = 0u; u8Idx < (uint8_t)sizeof(au8Depths); u8Idx++)
    {
        u8Rc = osal_snv_read(BmsFaultLog_V1SnvId((uint8_t)(u32Seq % au8Depths[u8Idx])),
                             (osalSnvLen_t)sizeof(BmsFaultLog_V1Record), &BmsFaultLog_astPend[0].stRec);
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
                               &BmsFaultLog_astPend[0].stRec);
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
                             &BmsFaultLog_astPend[0].stRec);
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
        (void)memset((uint8_t *)&BmsFaultLog_astPend[0].stRec + sizeof(BmsFaultLog_V1Record), 0xFF,
                     FLT_REC_BYTES - sizeof(BmsFaultLog_V1Record));
        BmsFaultLog_astPend[0].stRec.format = (uint8_t)(BMS_FAULT_LOG_FORMAT_V1 << 4);
        if (BmsFaultLog_Append(&BmsFaultLog_astPend[0].stRec) == false)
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

/** @brief The snapshot as the faults @p u32Edges rose. */
static void BmsFaultLog_Capture(BmsFaultLog_Record *pstRec, uint32_t u32Edges, const BmsAfe_Reading *pstReading,
                                uint8_t u8Periph, uint32_t u32CycleCount)
{
    uint8_t  u8Ch;
    uint8_t  u8Flags = 0u;
    uint32_t u32Stack;

    (void)memset(pstRec, 0, sizeof(*pstRec));
    pstRec->newFaults    = u32Edges;
    pstRec->periphFaults = u8Periph;
    pstRec->currentCa    = BMS_FAULT_LOG_NO_CURRENT;
    pstRec->cycleCount   = u32CycleCount;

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

    pstRec->format = (uint8_t)((BMS_FAULT_LOG_FORMAT_EVENT << 4) | u8Flags);
}

/** @brief Highest and lowest cell of @p pstReading, mV (0 if unknown). */
static void BmsFaultLog_CellRange(const BmsAfe_Reading *pstReading, uint16_t *pu16Max, uint16_t *pu16Min)
{
    uint8_t u8Ch;

    *pu16Max = 0u;
    *pu16Min = 0u;
    for (u8Ch = 0u; (pstReading != NULL) && (u8Ch < BMS_AFE_CHANNELS); u8Ch++)
    {
        int16_t s16Mv = pstReading->channelMv[u8Ch];

        if (((pstReading->cellMap & (1u << u8Ch)) == 0u) || (s16Mv <= 0))
        {
            continue;
        }
        if ((uint16_t)s16Mv > *pu16Max)
        {
            *pu16Max = (uint16_t)s16Mv;
        }
        if ((*pu16Min == 0u) || ((uint16_t)s16Mv < *pu16Min))
        {
            *pu16Min = (uint16_t)s16Mv;
        }
    }
}

/** @brief Unix seconds of an event at uptime @p u32AtS. */
static uint32_t BmsFaultLog_EpochAt(uint32_t u32AtS, uint64_t u64Epoch, uint32_t u32NowS)
{
    uint64_t u64Ago = (uint64_t)(u32NowS - u32AtS);
    uint64_t u64At  = (u64Epoch > u64Ago) ? (u64Epoch - u64Ago) : u64Epoch;

    return (u64At > 0xFFFFFFFEull) ? 0xFFFFFFFEu : (uint32_t)u64At;
}

/** @brief Fill in the clear time (cells set; 0: it cleared, but nobody saw when) and its CRC. */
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
    uint8_t  u8Slot   = BmsFaultLog_Prev(BmsFaultLog_u8Head);
    uint8_t  u8Used   = 0u;
    uint8_t  u8Step;

    for (u8Step = 0u; (u8Step < BMS_FAULT_LOG_DEPTH) && (u8Used < FLT_OPEN); u8Step++)
    {
        const BmsFaultLog_Record *pstRec = BmsFaultLog_Slot(u8Slot);

        if ((BmsFaultLog_IsValid(pstRec) == true) && (pstRec->seq < u32Below) &&
            (FLT_FORMAT(pstRec->format) != BMS_FAULT_LOG_FORMAT_V1))
        {
            uint32_t u32Open = pstRec->newFaults & ~u32Seen;

            if ((FLT_FORMAT(pstRec->format) == BMS_FAULT_LOG_FORMAT_EVENT) && (u32Open != 0u) &&
                (BmsFaultLog_IsBlank(BmsFaultLog_SlotOffset(u8Slot) + (uint32_t)FLT_CLEAR_OFFSET,
                                     FLT_CLEAR_BYTES) == true))
            {
                BmsFaultLog_astOpen[u8Used].u32Seq    = pstRec->seq;
                BmsFaultLog_astOpen[u8Used].u32Open   = u32Open;
                BmsFaultLog_astOpen[u8Used].u32Resume = u32Open;
                BmsFaultLog_astOpen[u8Used].u8Slot    = u8Slot;
                u8Used++;
            }
            u32Seen |= pstRec->newFaults;
            u32Below = pstRec->seq;
        }
        u8Slot = BmsFaultLog_Prev(u8Slot);
    }
}

/** @brief Faults from before the reset that have not been seen active again. */
static uint32_t BmsFaultLog_Resuming(void)
{
    uint32_t u32Bits = 0u;
    uint8_t  u8Idx;

    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        u32Bits |= BmsFaultLog_astOpen[u8Idx].u32Resume;
    }
    return u32Bits;
}

/** @brief @p u32Risen are active again. */
static void BmsFaultLog_Resumed(uint32_t u32Risen)
{
    uint8_t u8Idx;

    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        BmsFaultLog_astOpen[u8Idx].u32Resume &= ~u32Risen;
    }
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

        if (pstOpen->u32Resume != 0u)
        {
            pstOpen->u32Open &= ~pstOpen->u32Resume;
            pstOpen->u32Resume = 0u;
            pstOpen->bUnknown  = (pstOpen->u32Open == 0u);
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
        u32Bits |= BmsFaultLog_astPend[u8Idx].u32Open;
    }
    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        u32Bits |= BmsFaultLog_astOpen[u8Idx].u32Open;
    }
    return u32Bits;
}

/** @brief New faults: a record of their own, or into the newest waiting one if none is free. */
static void BmsFaultLog_Rise(uint32_t u32Edges, const BmsAfe_Reading *pstReading, uint32_t u32NowS,
                             uint8_t u8Periph, uint32_t u32CycleCount)
{
    BmsFaultLog_Pending *pstPend;

    if (BmsFaultLog_u8Pending == FLT_PENDING)
    {
        pstPend = &BmsFaultLog_astPend[BmsFaultLog_u8Pending - 1u];
        pstPend->stRec.newFaults |= u32Edges;
        pstPend->u32Open         |= u32Edges;
        if (pstPend->stRec.merged < UINT8_MAX)
        {
            pstPend->stRec.merged++;
        }
        if (BmsFaultLog_u16MergedTotal < UINT16_MAX)
        {
            BmsFaultLog_u16MergedTotal++;
        }
        return;
    }

    pstPend = &BmsFaultLog_astPend[BmsFaultLog_u8Pending];
    BmsFaultLog_u8Pending++;
    BmsFaultLog_Capture(&pstPend->stRec, u32Edges, pstReading, u8Periph, u32CycleCount);
    pstPend->u32Open  = u32Edges;
    pstPend->u32RiseS = u32NowS;
}

/** @brief Faults that ended: a record is closed once all of its own have. */
static void BmsFaultLog_Clear(uint32_t u32Edges, const BmsAfe_Reading *pstReading, uint32_t u32NowS)
{
    uint8_t u8Idx;

    for (u8Idx = 0u; u8Idx < BmsFaultLog_u8Pending; u8Idx++)
    {
        BmsFaultLog_Pending *pstPend = &BmsFaultLog_astPend[u8Idx];

        if ((pstPend->u32Open & u32Edges) != 0u)
        {
            pstPend->u32Open &= ~u32Edges;
            if (pstPend->u32Open == 0u)
            {
                pstPend->u32ClearS = u32NowS;
                BmsFaultLog_CellRange(pstReading, &pstPend->stRec.clearMaxMv, &pstPend->stRec.clearMinMv);
            }
        }
    }
    for (u8Idx = 0u; u8Idx < FLT_OPEN; u8Idx++)
    {
        BmsFaultLog_OpenRec *pstOpen = &BmsFaultLog_astOpen[u8Idx];

        if ((pstOpen->u32Open & u32Edges) != 0u)
        {
            pstOpen->u32Open &= ~u32Edges;
            pstOpen->u32Resume &= ~u32Edges;
            if (pstOpen->u32Open == 0u)
            {
                pstOpen->u32ClearS = u32NowS;
                BmsFaultLog_CellRange(pstReading, &pstOpen->u16MaxMv, &pstOpen->u16MinMv);
            }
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

/** @brief STARTUP: forget the waiting records whose faults are all gone. */
static void BmsFaultLog_DropCleared(void)
{
    uint8_t u8Idx = 0u;

    while (u8Idx < BmsFaultLog_u8Pending)
    {
        if (BmsFaultLog_astPend[u8Idx].u32Open == 0u)
        {
            BmsFaultLog_Remove(u8Idx);
        }
        else
        {
            BmsFaultLog_astPend[u8Idx].stRec.newFaults = BmsFaultLog_astPend[u8Idx].u32Open;
            u8Idx++;
        }
    }
}

/*============================================================================*/
/*                              FLASH WRITES                                  */
/*============================================================================*/

/** @brief Remember a written record whose faults are still active (the oldest makes room). */
static void BmsFaultLog_Track(uint8_t u8Slot, uint32_t u32Seq, uint32_t u32Open)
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
    pstUse->u32Seq  = u32Seq;
    pstUse->u32Open = u32Open;
    pstUse->u8Slot  = u8Slot;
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
        const BmsFaultLog_Record *pstRec  = BmsFaultLog_Slot(pstOpen->u8Slot);
        uint32_t                  u32At   = BmsFaultLog_SlotOffset(pstOpen->u8Slot) + (uint32_t)FLT_CLEAR_OFFSET;

        if ((pstOpen->u32Seq == 0u) || (pstOpen->u32Open != 0u) ||
            ((u64Epoch == 0u) && (pstOpen->bUnknown == false)))
        {
            continue;
        }

        /* The ring may have come round and erased it. */
        if ((BmsFaultLog_IsValid(pstRec) == true) && (pstRec->seq == pstOpen->u32Seq) &&
            (BmsFaultLog_IsBlank(u32At, FLT_CLEAR_BYTES) == true))
        {
            BmsFaultLog_stRead            = *pstRec; /* no read-out is in progress (bHeld) */
            BmsFaultLog_stRead.clearMaxMv = pstOpen->u16MaxMv;
            BmsFaultLog_stRead.clearMinMv = pstOpen->u16MinMv;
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
    if (pstPend->u32Open == 0u)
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
    if (pstPend->u32Open != 0u)
    {
        BmsFaultLog_Track(BmsFaultLog_Prev(BmsFaultLog_u8Head), pstRec->seq, pstPend->u32Open);
    }
    BmsFaultLog_Remove(0u);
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
    BmsFaultLog_u32StartupEndS   = u32NowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    BmsFaultLog_u32NextAtS       = BmsFaultLog_u32StartupEndS;
    BmsFaultLog_bInStartup       = true;
    BmsFaultLog_bClockSet        = false;
    BmsFaultLog_u8Pending        = 0u;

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
    (void)memset(BmsFaultLog_astPend, 0, sizeof(BmsFaultLog_astPend));
    (void)memset(BmsFaultLog_astOpen, 0, sizeof(BmsFaultLog_astOpen));
    BmsFaultLog_u32ResumeEndS = u32NowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    BmsFaultLog_u32ViewSeq    = 0u;
    BmsFaultLog_Resume();
}

void BmsFaultLog_StepWithClear(uint32_t u32Risen, uint32_t u32Cleared, const BmsAfe_Reading *pstReading,
                               uint64_t u64Epoch, uint32_t u32NowS, uint8_t u8Periph, bool bMayWrite,
                               uint32_t u32CycleCount)
{
    uint32_t u32Tracked;
    uint32_t u32New;
    uint32_t u32Again;

    BmsFaultLog_bClockSet = (u64Epoch != 0u);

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
    u32Again   = BmsFaultLog_Resuming() & u32Risen; /* first seen since the reset: not a new one */
    BmsFaultLog_Resumed(u32Again);
    BmsFaultLog_ResumeExpire(u32NowS);
    BmsFaultLog_Clear(u32Cleared & u32Tracked, pstReading, u32NowS);
    u32New = u32Risen & ~(u32Tracked & ~u32Cleared) & ~u32Again; /* one still active is in its record already */
    if (u32New != 0u)
    {
        BmsFaultLog_Rise(u32New, pstReading, u32NowS, u8Periph, u32CycleCount);
        BmsFaultLog_Clear(u32New & u32Cleared & ~u32Tracked, pstReading, u32NowS);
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

void BmsFaultLog_Step(uint32_t u32Risen, const BmsAfe_Reading *pstReading, uint64_t u64Epoch, uint32_t u32NowS,
                      uint8_t u8Periph, bool bMayWrite)
{
    BmsFaultLog_StepWithClear(u32Risen, 0u, pstReading, u64Epoch, u32NowS, u8Periph, bMayWrite, 0u);
}

/** @brief An EVENT record as readers know it: FULL, clear time (0 if none), crc over bytes 0..93. */
static const BmsFaultLog_Record *BmsFaultLog_Out(const BmsFaultLog_Record *pstRec)
{
    BmsFaultLog_Record *pstOut = &BmsFaultLog_stRead;

    if (FLT_FORMAT(pstRec->format) != BMS_FAULT_LOG_FORMAT_EVENT)
    {
        return pstRec;
    }

    *pstOut = *pstRec;
    if ((pstOut->clearEpoch == UINT32_MAX) ||
        (BmsCrc16(BmsFaultLog_ClearBytes(pstOut), FLT_CLEAR_CRC_LEN) != pstOut->clearCrc))
    {
        (void)memset(BmsFaultLog_ClearBytes(pstOut), 0, FLT_CLEAR_CRC_LEN);
    }
    pstOut->clearCrc = 0u;
    pstOut->format   = (uint8_t)((BMS_FAULT_LOG_FORMAT_FULL << 4) | (pstOut->format & 0x0Fu));
    pstOut->crc      = BmsFaultLog_Crc(pstOut);
    return pstOut;
}

const BmsFaultLog_Record *BmsFaultLog_Read(uint8_t u8Age)
{
    uint8_t  u8Slot = BmsFaultLog_Prev(BmsFaultLog_u8Head);
    uint8_t  u8Seen = 0u;
    uint8_t  u8Step;
    uint32_t u32Below;

    /* A record can be written between two reads. Ages keep counting from the same one, or the
     * reader would get a record twice; age 0 starts again at the newest. */
    if ((u8Age == 0u) || (BmsFaultLog_u32ViewSeq == 0u))
    {
        BmsFaultLog_u32ViewSeq = BmsFaultLog_u32LastSeq;
    }
    u32Below = BmsFaultLog_u32ViewSeq + 1u;

    /* Walk back from the newest: valid records come in falling sequence order. */
    for (u8Step = 0u; (u8Step < BMS_FAULT_LOG_DEPTH) && (u8Age < BMS_FAULT_LOG_DEPTH); u8Step++)
    {
        const BmsFaultLog_Record *pstRec = BmsFaultLog_Slot(u8Slot);

        if ((BmsFaultLog_IsValid(pstRec) == true) && (pstRec->seq < u32Below))
        {
            if (u8Seen == u8Age)
            {
                BmsFaultLog_bHeld = true;
                return BmsFaultLog_Out(pstRec);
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
        u32Pending |= BmsFaultLog_astPend[u8Idx].stRec.newFaults;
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
                            : bWait                ? (uint8_t)BMS_FAULT_LOG_WAIT_SLOT
                                                   : (uint8_t)BMS_FAULT_LOG_IDLE;
}
