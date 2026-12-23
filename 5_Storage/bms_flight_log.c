/**
 * @file  bms_flight_log.c
 * @brief Flight History — 10-record NVOCMP ring buffer (BLE task only).
 */
#include "bms_flight_log.h"

#include <stddef.h>
#include <string.h>

#include "5_Storage/bms_config.h"
#include "5_Storage/bms_crc.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"
#include "ti/common/nv/nvintf.h"
#include <ti/common/nv/nvocmp.h>

#define FLTLOG_SUBID_HDR  (0u)
#define FLTLOG_SUBID_REC0 (1u)

typedef struct
{
    uint32_t lastSeq;
    uint8_t  magic;
    uint8_t  version;
    uint16_t head;
    uint16_t count;
    uint16_t crc;
} BmsFlightLog_Header;

_Static_assert(sizeof(BmsFlightLog_Record) == 32u, "flight log record must be 32 bytes");
_Static_assert(offsetof(BmsFlightLog_Record, crc) == 30u, "flight log record CRC offset");
_Static_assert(sizeof(BmsFlightLog_Header) == 12u, "flight log header must be 12 bytes");
_Static_assert(offsetof(BmsFlightLog_Header, crc) == 10u, "flight log header CRC offset");

static BmsFlightLog_Header BmsFlightLog_stHdr;
static uint16_t            BmsFlightLog_u16LastCycle;
static bool                BmsFlightLog_bLastValid;

static bool BmsFlightLog_LoadNv(NVINTF_nvFuncts_t *pstNv)
{
    (void)memset(pstNv, 0, sizeof(*pstNv));
    NVOCMP_loadApiPtrsMin(pstNv);
    return (pstNv->readItem != NULL) && (pstNv->writeItem != NULL);
}

static NVINTF_itemID_t BmsFlightLog_ItemId(uint16_t u16SubId)
{
    NVINTF_itemID_t stId = { .systemID = NVINTF_SYSID_APP,
                             .itemID   = BMS_FLIGHT_LOG_ITEMID,
                             .subID    = u16SubId };
    return stId;
}

static bool BmsFlightLog_LoadHeader(const NVINTF_nvFuncts_t *pstNv)
{
    if (pstNv->readItem(BmsFlightLog_ItemId(FLTLOG_SUBID_HDR), 0u, (uint16_t)sizeof(BmsFlightLog_stHdr),
                        &BmsFlightLog_stHdr) != SUCCESS)
    {
        return false;
    }

    if ((BmsFlightLog_stHdr.magic != BMS_FLIGHT_LOG_MAGIC) ||
        (BmsFlightLog_stHdr.version != BMS_FLIGHT_LOG_VERSION) ||
        (BmsFlightLog_stHdr.crc != BmsCrc16(&BmsFlightLog_stHdr, offsetof(BmsFlightLog_Header, crc))))
    {
        return false;
    }

    if (BmsFlightLog_stHdr.head >= BMS_FLIGHT_LOG_DEPTH)
    {
        BmsFlightLog_stHdr.head = 0u;
    }
    if (BmsFlightLog_stHdr.count > BMS_FLIGHT_LOG_DEPTH)
    {
        BmsFlightLog_stHdr.count = BMS_FLIGHT_LOG_DEPTH;
    }
    return true;
}

static bool BmsFlightLog_SaveHeader(const NVINTF_nvFuncts_t *pstNv)
{
    BmsFlightLog_stHdr.crc = BmsCrc16(&BmsFlightLog_stHdr, offsetof(BmsFlightLog_Header, crc));
    return pstNv->writeItem(BmsFlightLog_ItemId(FLTLOG_SUBID_HDR), (uint16_t)sizeof(BmsFlightLog_stHdr),
                            &BmsFlightLog_stHdr) == SUCCESS;
}

static bool BmsFlightLog_ReadSlot(const NVINTF_nvFuncts_t *pstNv, uint8_t u8Slot, BmsFlightLog_Record *pstOut)
{
    if (pstNv->readItem(BmsFlightLog_ItemId((uint16_t)(FLTLOG_SUBID_REC0 + u8Slot)), 0u,
                        (uint16_t)sizeof(*pstOut), pstOut) != SUCCESS)
    {
        return false;
    }
    return pstOut->crc == BmsCrc16(pstOut, offsetof(BmsFlightLog_Record, crc));
}

#if (BMS_FLIGHT_LOG_DUMMY == 1)
static void BmsFlightLog_SeedDummy(void)
{
    static const uint16_t au16Cycle[BMS_FLIGHT_LOG_DEPTH] = { 303u, 304u, 305u, 306u, 307u,
                                                              308u, 309u, 310u, 311u, 312u };
    static const uint16_t au16Min[BMS_FLIGHT_LOG_DEPTH]   = { 18u, 22u, 15u, 27u, 20u, 24u, 12u, 30u, 19u, 23u };
#if defined(BMS_CFG_DEFAULT_CELLS) && (BMS_CFG_DEFAULT_CELLS == 6u)
    static const uint16_t au16Wh[BMS_FLIGHT_LOG_DEPTH]    = { 210u, 255u, 180u, 300u, 240u,
                                                              270u, 150u, 330u, 225u, 260u };
    static const uint16_t au16W[BMS_FLIGHT_LOG_DEPTH]     = { 700u, 695u, 720u, 667u, 720u,
                                                              675u, 750u, 660u, 710u, 678u };
#elif defined(BMS_CFG_DEFAULT_CELLS) && (BMS_CFG_DEFAULT_CELLS == 12u)
    /* 12S dummy values (12/14 of 14S; 660 Wh still exercises u32 centi-Wh > 655.35 Wh). */
    static const uint16_t au16Wh[BMS_FLIGHT_LOG_DEPTH]    = { 420u, 510u, 360u, 600u, 480u,
                                                              540u, 300u, 660u, 450u, 520u };
    static const uint16_t au16W[BMS_FLIGHT_LOG_DEPTH]     = { 1400u, 1390u, 1440u, 1333u, 1440u,
                                                              1350u, 1500u, 1320u, 1420u, 1356u };
#else
    /* 14S values exceed 655.35 Wh to exercise the u32 centi-Wh encoding without overflow. */
    static const uint16_t au16Wh[BMS_FLIGHT_LOG_DEPTH]    = { 490u, 595u, 420u, 700u, 560u,
                                                              630u, 350u, 770u, 525u, 607u };
    static const uint16_t au16W[BMS_FLIGHT_LOG_DEPTH]     = { 1633u, 1622u, 1680u, 1556u, 1680u,
                                                              1575u, 1750u, 1540u, 1657u, 1582u };
#endif
    static const uint8_t  au8AvgA[BMS_FLIGHT_LOG_DEPTH]   = { 31u, 28u, 33u, 26u, 30u, 27u, 35u, 25u, 32u, 29u };
    static const uint8_t  au8PeakA[BMS_FLIGHT_LOG_DEPTH]  = { 42u, 38u, 47u, 33u, 40u, 36u, 50u, 31u, 44u, 37u };
    static const uint16_t au16LowMv[BMS_FLIGHT_LOG_DEPTH] = { 3600u, 3720u, 3450u, 3800u, 3660u,
                                                              3740u, 3300u, 3850u, 3640u, 3700u };
    static const int8_t   as8TempC[BMS_FLIGHT_LOG_DEPTH]  = { 35, 28, 42, 30, 38, 32, 55, 26, 40, 33 };
    static const uint8_t  au8Soh[BMS_FLIGHT_LOG_DEPTH]    = { 97u, 98u, 95u, 99u, 96u, 98u, 92u, 99u, 97u, 98u };
    static const uint8_t  au8Dod[BMS_FLIGHT_LOG_DEPTH]    = { 62u, 55u, 70u, 48u, 60u, 53u, 78u, 45u, 64u, 57u };
    static const uint8_t  au8Fault[BMS_FLIGHT_LOG_DEPTH]  = { 0u, 0u, 1u, 0u, 0u, 0u, 2u, 0u, 1u, 0u };
    const uint32_t        u32BaseEpoch                    = 1781784000u; /* 2026-06-18 12:00 UTC */
    uint8_t               u8Idx;

    if (BmsFlightLog_stHdr.count > 0u)
    {
        return;
    }

    for (u8Idx = 0u; u8Idx < BMS_FLIGHT_LOG_DEPTH; u8Idx++)
    {
        BmsFlightLog_Snapshot stSnap;

        stSnap.flightTimeMin = au16Min[u8Idx];
        stSnap.energyCwh     = (uint32_t)au16Wh[u8Idx] * 100u;
        stSnap.avgPowerDw    = (uint16_t)(au16W[u8Idx] * 10u);
        stSnap.avgCurrentDa  = (int16_t)((int16_t)au8AvgA[u8Idx] * 10);
        stSnap.peakCurrentDa = (int16_t)((int16_t)au8PeakA[u8Idx] * 10);
        stSnap.lowestCellMv  = au16LowMv[u8Idx];
        stSnap.maxTempDc     = (int16_t)((int16_t)as8TempC[u8Idx] * 10);
        stSnap.sohPct        = au8Soh[u8Idx];
        stSnap.dodPct        = au8Dod[u8Idx];
        stSnap.numFaults     = au8Fault[u8Idx];

        (void)BmsFlightLog_Capture(au16Cycle[u8Idx],
                                   u32BaseEpoch - ((uint32_t)(BMS_FLIGHT_LOG_DEPTH - 1u - u8Idx) * 86400u),
                                   &stSnap);
    }
}
#endif

void BmsFlightLog_Init(void)
{
    NVINTF_nvFuncts_t stNv;

    (void)memset(&BmsFlightLog_stHdr, 0, sizeof(BmsFlightLog_stHdr));
    BmsFlightLog_u16LastCycle = 0u;
    BmsFlightLog_bLastValid   = false;

    if ((BmsFlightLog_LoadNv(&stNv) == true) && (BmsFlightLog_LoadHeader(&stNv) == true))
    {
        if (BmsFlightLog_stHdr.count > 0u)
        {
            BmsFlightLog_Record stNewest;
            uint8_t u8Slot = (uint8_t)((BmsFlightLog_stHdr.head + BMS_FLIGHT_LOG_DEPTH - 1u) %
                                       BMS_FLIGHT_LOG_DEPTH);
            if (BmsFlightLog_ReadSlot(&stNv, u8Slot, &stNewest) == true)
            {
                BmsFlightLog_u16LastCycle = stNewest.cycleCount;
                BmsFlightLog_bLastValid   = true;
            }
        }
    }
    else
    {
        BmsFlightLog_stHdr.lastSeq = 0u;
        BmsFlightLog_stHdr.magic   = BMS_FLIGHT_LOG_MAGIC;
        BmsFlightLog_stHdr.version = BMS_FLIGHT_LOG_VERSION;
        BmsFlightLog_stHdr.head    = 0u;
        BmsFlightLog_stHdr.count   = 0u;
    }

#if (BMS_FLIGHT_LOG_DUMMY == 1)
    BmsFlightLog_SeedDummy();
#endif
}

bool BmsFlightLog_Capture(uint16_t u16CycleCount, uint32_t u32EpochS, const BmsFlightLog_Snapshot *pstSnap)
{
    NVINTF_nvFuncts_t   stNv;
    BmsFlightLog_Record stRec;
    uint32_t            u32NextSeq;
    uint8_t             u8Slot;

    if ((pstSnap == NULL) || (BmsFlightLog_stHdr.lastSeq >= (UINT32_MAX - 1u)))
    {
        return false;
    }
    if ((BmsFlightLog_bLastValid == true) && (BmsFlightLog_u16LastCycle == u16CycleCount))
    {
        return false;
    }
    if (BmsFlightLog_LoadNv(&stNv) == false)
    {
        return false;
    }

    u32NextSeq = BmsFlightLog_stHdr.lastSeq + 1u;
    (void)memset(&stRec, 0, sizeof(stRec));
    stRec.seq           = u32NextSeq;
    stRec.epochTime     = u32EpochS;
    stRec.energyCwh     = pstSnap->energyCwh;
    stRec.cycleCount    = u16CycleCount;
    stRec.flightTimeMin = pstSnap->flightTimeMin;
    stRec.avgPowerDw    = pstSnap->avgPowerDw;
    stRec.avgCurrentDa  = pstSnap->avgCurrentDa;
    stRec.peakCurrentDa = pstSnap->peakCurrentDa;
    stRec.lowestCellMv  = pstSnap->lowestCellMv;
    stRec.maxTempDc     = pstSnap->maxTempDc;
    stRec.sohPct        = pstSnap->sohPct;
    stRec.dodPct        = pstSnap->dodPct;
    stRec.numFaults     = pstSnap->numFaults;
    stRec.crc           = BmsCrc16(&stRec, offsetof(BmsFlightLog_Record, crc));

    u8Slot = (uint8_t)BmsFlightLog_stHdr.head;
    if (stNv.writeItem(BmsFlightLog_ItemId((uint16_t)(FLTLOG_SUBID_REC0 + u8Slot)), (uint16_t)sizeof(stRec),
                       &stRec) != SUCCESS)
    {
        return false;
    }

    BmsFlightLog_stHdr.lastSeq = u32NextSeq;
    BmsFlightLog_stHdr.head    = (uint16_t)((BmsFlightLog_stHdr.head + 1u) % BMS_FLIGHT_LOG_DEPTH);
    if (BmsFlightLog_stHdr.count < BMS_FLIGHT_LOG_DEPTH)
    {
        BmsFlightLog_stHdr.count++;
    }
    (void)BmsFlightLog_SaveHeader(&stNv);

    BmsFlightLog_u16LastCycle = u16CycleCount;
    BmsFlightLog_bLastValid   = true;
    return true;
}

bool BmsFlightLog_Read(uint8_t u8Age, BmsFlightLog_Record *pstOut)
{
    NVINTF_nvFuncts_t stNv;
    uint8_t           u8Slot;

    if ((pstOut == NULL) || (u8Age >= BmsFlightLog_stHdr.count) || (BmsFlightLog_LoadNv(&stNv) == false))
    {
        return false;
    }

    u8Slot = (uint8_t)((BmsFlightLog_stHdr.head + BMS_FLIGHT_LOG_DEPTH - 1u - u8Age) % BMS_FLIGHT_LOG_DEPTH);
    if (BmsFlightLog_ReadSlot(&stNv, u8Slot, pstOut) == false)
    {
        (void)memset(pstOut, 0, sizeof(*pstOut));
        return false;
    }
    return true;
}

uint8_t BmsFlightLog_Count(void)
{
    return (uint8_t)BmsFlightLog_stHdr.count;
}

uint32_t BmsFlightLog_LastSeq(void)
{
    return BmsFlightLog_stHdr.lastSeq;
}
