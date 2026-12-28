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
    uint8_t magic;
    uint8_t version;
    uint16_t head;
    uint16_t count;
    uint16_t crc;
} BmsFlightLog_Header;

_Static_assert(sizeof(BmsFlightLog_Record) == 32u, "flight log record must be 32 bytes");
_Static_assert(offsetof(BmsFlightLog_Record, crc) == 30u, "flight log record CRC offset");
_Static_assert(sizeof(BmsFlightLog_Header) == 12u, "flight log header must be 12 bytes");
_Static_assert(offsetof(BmsFlightLog_Header, crc) == 10u, "flight log header CRC offset");

static BmsFlightLog_Header flight_hdr;
static uint16_t flight_lastCycle;
static bool flight_lastValid;

static bool BmsFlightLog_LoadNv(NVINTF_nvFuncts_t *nv)
{
    (void)memset(nv, 0, sizeof(*nv));
    NVOCMP_loadApiPtrsMin(nv);
    return (nv->readItem != NULL) && (nv->writeItem != NULL);
}

static NVINTF_itemID_t BmsFlightLog_ItemId(uint16_t subId)
{
    NVINTF_itemID_t id = {.systemID = NVINTF_SYSID_APP, .itemID = BMS_FLIGHT_LOG_ITEMID, .subID = subId};
    return id;
}

static bool BmsFlightLog_LoadHeader(const NVINTF_nvFuncts_t *nv)
{
    if (nv->readItem(BmsFlightLog_ItemId(FLTLOG_SUBID_HDR), 0u, (uint16_t)sizeof(flight_hdr), &flight_hdr) != SUCCESS)
    {
        return false;
    }

    if ((flight_hdr.magic != BMS_FLIGHT_LOG_MAGIC) || (flight_hdr.version != BMS_FLIGHT_LOG_VERSION) ||
        (flight_hdr.crc != BmsCrc16(&flight_hdr, offsetof(BmsFlightLog_Header, crc))))
    {
        return false;
    }

    if (flight_hdr.head >= BMS_FLIGHT_LOG_DEPTH)
    {
        flight_hdr.head = 0u;
    }
    if (flight_hdr.count > BMS_FLIGHT_LOG_DEPTH)
    {
        flight_hdr.count = BMS_FLIGHT_LOG_DEPTH;
    }
    return true;
}

static bool BmsFlightLog_SaveHeader(const NVINTF_nvFuncts_t *nv)
{
    flight_hdr.crc = BmsCrc16(&flight_hdr, offsetof(BmsFlightLog_Header, crc));
    return nv->writeItem(BmsFlightLog_ItemId(FLTLOG_SUBID_HDR), (uint16_t)sizeof(flight_hdr), &flight_hdr) == SUCCESS;
}

static bool BmsFlightLog_ReadSlot(const NVINTF_nvFuncts_t *nv, uint8_t slot, BmsFlightLog_Record *out)
{
    if (nv->readItem(BmsFlightLog_ItemId((uint16_t)(FLTLOG_SUBID_REC0 + slot)), 0u, (uint16_t)sizeof(*out), out) !=
        SUCCESS)
    {
        return false;
    }
    return out->crc == BmsCrc16(out, offsetof(BmsFlightLog_Record, crc));
}

#if (BMS_FLIGHT_LOG_DUMMY == 1)
static void BmsFlightLog_SeedDummy(void)
{
    static const uint16_t cycle[BMS_FLIGHT_LOG_DEPTH] = {303u, 304u, 305u, 306u, 307u, 308u, 309u, 310u, 311u, 312u};
    static const uint16_t minList[BMS_FLIGHT_LOG_DEPTH] = {18u, 22u, 15u, 27u, 20u, 24u, 12u, 30u, 19u, 23u};
#if defined(BMS_CFG_DEFAULT_CELLS) && (BMS_CFG_DEFAULT_CELLS == 6u)
    static const uint16_t wh[BMS_FLIGHT_LOG_DEPTH] = {210u, 255u, 180u, 300u, 240u, 270u, 150u, 330u, 225u, 260u};
    static const uint16_t w[BMS_FLIGHT_LOG_DEPTH] = {700u, 695u, 720u, 667u, 720u, 675u, 750u, 660u, 710u, 678u};
#elif defined(BMS_CFG_DEFAULT_CELLS) && (BMS_CFG_DEFAULT_CELLS == 12u)
    /* 12S dummy values (12/14 of 14S; 660 Wh still exercises u32 centi-Wh > 655.35 Wh). */
    static const uint16_t wh[BMS_FLIGHT_LOG_DEPTH] = {420u, 510u, 360u, 600u, 480u, 540u, 300u, 660u, 450u, 520u};
    static const uint16_t w[BMS_FLIGHT_LOG_DEPTH] = {1400u, 1390u, 1440u, 1333u, 1440u,
                                                     1350u, 1500u, 1320u, 1420u, 1356u};
#else
    /* 14S values exceed 655.35 Wh to exercise the u32 centi-Wh encoding without overflow. */
    static const uint16_t wh[BMS_FLIGHT_LOG_DEPTH] = {490u, 595u, 420u, 700u, 560u, 630u, 350u, 770u, 525u, 607u};
    static const uint16_t w[BMS_FLIGHT_LOG_DEPTH] = {1633u, 1622u, 1680u, 1556u, 1680u,
                                                     1575u, 1750u, 1540u, 1657u, 1582u};
#endif
    static const uint8_t avgA[BMS_FLIGHT_LOG_DEPTH] = {31u, 28u, 33u, 26u, 30u, 27u, 35u, 25u, 32u, 29u};
    static const uint8_t peakA[BMS_FLIGHT_LOG_DEPTH] = {42u, 38u, 47u, 33u, 40u, 36u, 50u, 31u, 44u, 37u};
    static const uint16_t lowMv[BMS_FLIGHT_LOG_DEPTH] = {3600u, 3720u, 3450u, 3800u, 3660u,
                                                         3740u, 3300u, 3850u, 3640u, 3700u};
    static const int8_t tempC[BMS_FLIGHT_LOG_DEPTH] = {35, 28, 42, 30, 38, 32, 55, 26, 40, 33};
    static const uint8_t soh[BMS_FLIGHT_LOG_DEPTH] = {97u, 98u, 95u, 99u, 96u, 98u, 92u, 99u, 97u, 98u};
    static const uint8_t dod[BMS_FLIGHT_LOG_DEPTH] = {62u, 55u, 70u, 48u, 60u, 53u, 78u, 45u, 64u, 57u};
    static const uint8_t fault[BMS_FLIGHT_LOG_DEPTH] = {0u, 0u, 1u, 0u, 0u, 0u, 2u, 0u, 1u, 0u};
    const uint32_t baseEpoch = 1781784000u; /* 2026-06-18 12:00 UTC */
    uint8_t idx;

    if (flight_hdr.count > 0u)
    {
        return;
    }

    for (idx = 0u; idx < BMS_FLIGHT_LOG_DEPTH; idx++)
    {
        BmsFlightLog_Snapshot snap;

        snap.flightTimeMin = minList[idx];
        snap.energyCwh = (uint32_t)wh[idx] * 100u;
        snap.avgPowerDw = (uint16_t)(w[idx] * 10u);
        snap.avgCurrentDa = (int16_t)((int16_t)avgA[idx] * 10);
        snap.peakCurrentDa = (int16_t)((int16_t)peakA[idx] * 10);
        snap.lowestCellMv = lowMv[idx];
        snap.maxTempDc = (int16_t)((int16_t)tempC[idx] * 10);
        snap.sohPct = soh[idx];
        snap.dodPct = dod[idx];
        snap.numFaults = fault[idx];

        (void)BmsFlightLog_Capture(cycle[idx], baseEpoch - ((uint32_t)(BMS_FLIGHT_LOG_DEPTH - 1u - idx) * 86400u),
                                   &snap);
    }
}
#endif

void BmsFlightLog_Init(void)
{
    NVINTF_nvFuncts_t nv;

    (void)memset(&flight_hdr, 0, sizeof(flight_hdr));
    flight_lastCycle = 0u;
    flight_lastValid = false;

    if ((BmsFlightLog_LoadNv(&nv) == true) && (BmsFlightLog_LoadHeader(&nv) == true))
    {
        if (flight_hdr.count > 0u)
        {
            BmsFlightLog_Record newest;
            uint8_t slot = (uint8_t)((flight_hdr.head + BMS_FLIGHT_LOG_DEPTH - 1u) % BMS_FLIGHT_LOG_DEPTH);
            if (BmsFlightLog_ReadSlot(&nv, slot, &newest) == true)
            {
                flight_lastCycle = newest.cycleCount;
                flight_lastValid = true;
            }
        }
    }
    else
    {
        flight_hdr.lastSeq = 0u;
        flight_hdr.magic = BMS_FLIGHT_LOG_MAGIC;
        flight_hdr.version = BMS_FLIGHT_LOG_VERSION;
        flight_hdr.head = 0u;
        flight_hdr.count = 0u;
    }

#if (BMS_FLIGHT_LOG_DUMMY == 1)
    BmsFlightLog_SeedDummy();
#endif
}

bool BmsFlightLog_Capture(uint16_t cycleCountValue, uint32_t epochS, const BmsFlightLog_Snapshot *snap)
{
    NVINTF_nvFuncts_t nv;
    BmsFlightLog_Record rec;
    uint32_t nextSeq;
    uint8_t slot;

    if ((snap == NULL) || (flight_hdr.lastSeq >= (UINT32_MAX - 1u)))
    {
        return false;
    }
    if ((flight_lastValid == true) && (flight_lastCycle == cycleCountValue))
    {
        return false;
    }
    if (BmsFlightLog_LoadNv(&nv) == false)
    {
        return false;
    }

    nextSeq = flight_hdr.lastSeq + 1u;
    (void)memset(&rec, 0, sizeof(rec));
    rec.seq = nextSeq;
    rec.epochTime = epochS;
    rec.energyCwh = snap->energyCwh;
    rec.cycleCount = cycleCountValue;
    rec.flightTimeMin = snap->flightTimeMin;
    rec.avgPowerDw = snap->avgPowerDw;
    rec.avgCurrentDa = snap->avgCurrentDa;
    rec.peakCurrentDa = snap->peakCurrentDa;
    rec.lowestCellMv = snap->lowestCellMv;
    rec.maxTempDc = snap->maxTempDc;
    rec.sohPct = snap->sohPct;
    rec.dodPct = snap->dodPct;
    rec.numFaults = snap->numFaults;
    rec.crc = BmsCrc16(&rec, offsetof(BmsFlightLog_Record, crc));

    slot = (uint8_t)flight_hdr.head;
    if (nv.writeItem(BmsFlightLog_ItemId((uint16_t)(FLTLOG_SUBID_REC0 + slot)), (uint16_t)sizeof(rec), &rec) != SUCCESS)
    {
        return false;
    }

    flight_hdr.lastSeq = nextSeq;
    flight_hdr.head = (uint16_t)((flight_hdr.head + 1u) % BMS_FLIGHT_LOG_DEPTH);
    if (flight_hdr.count < BMS_FLIGHT_LOG_DEPTH)
    {
        flight_hdr.count++;
    }
    (void)BmsFlightLog_SaveHeader(&nv);

    flight_lastCycle = cycleCountValue;
    flight_lastValid = true;
    return true;
}

bool BmsFlightLog_Read(uint8_t age, BmsFlightLog_Record *out)
{
    NVINTF_nvFuncts_t nv;
    uint8_t slot;

    if ((out == NULL) || (age >= flight_hdr.count) || (BmsFlightLog_LoadNv(&nv) == false))
    {
        return false;
    }

    slot = (uint8_t)((flight_hdr.head + BMS_FLIGHT_LOG_DEPTH - 1u - age) % BMS_FLIGHT_LOG_DEPTH);
    if (BmsFlightLog_ReadSlot(&nv, slot, out) == false)
    {
        (void)memset(out, 0, sizeof(*out));
        return false;
    }
    return true;
}

uint8_t BmsFlightLog_Count(void)
{
    return (uint8_t)flight_hdr.count;
}

uint32_t BmsFlightLog_LastSeq(void)
{
    return flight_hdr.lastSeq;
}
