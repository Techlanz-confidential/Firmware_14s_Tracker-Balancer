/**
 * @file  bms_thresholds.c
 * @brief Protection thresholds: defaults, range checks and the NVM record.
 * @see   bms_thresholds.h
 *
 *   BmsThresholds_Load()                         BmsThresholds_Save(t)
 *        |                                            |
 *   ReadSlot(A), ReadSlot(B)                     BmsThresholds_Valid(t)? -- no --> refused, nothing changes
 *        | CRC ok, version 2..6                       | yes
 *   the higher sequence number wins              write the older slot with sequence + 1
 *        | none                                       |
 *   ReadLegacy() (first firmware: one slot)      read it back: identical? -- no --> NVM error, the
 *        | none                                       | yes                        other slot stays
 *   BmsThresholds_Defaults()                     in use after the next start, too
 */
#include "bms_thresholds.h"
#include "bms_crc.h"
#include <ti/common/nv/nvintf.h>

#include <stddef.h>
#include <string.h>

#include "bms_nv_layout.h"

/*============================================================================*/
/*                                 LIMITS                                     */
/*============================================================================*/

#define BMS_THR_NV_ID BMS_NV_THRESHOLD_V1

#define BMS_THR_COV_MIN_MV (2000u)
#define BMS_THR_COV_MAX_MV (4500u)
#define BMS_THR_CUV_MIN_MV (2000u)
#define BMS_THR_CUV_MAX_MV (4500u)
/* Software exact 1 mV hysteresis covers any pair inside 2000..4500 mV (HW clamps 2..20 steps). */
#define BMS_THR_HYST_MAX_MV (2500u)
/* COV/CUV delay: TRM 13.6.1.2, 3.3 ms units with a 6.6 ms offset, codes 1..2047 = 10..6762 ms. */
#define BMS_THR_DELAY_MIN_MS    (10u)
#define BMS_THR_DELAY_MAX_MS    (6700u)
#define BMS_THR_OT_MIN_DC       (450)
#define BMS_THR_OT_MAX_DC       (850)
#define BMS_THR_OT_CLEAR_MIN_DC (350)
#define BMS_THR_UT_MIN_DC       (-200)
#define BMS_THR_UT_MAX_DC       (100)
#define BMS_THR_UT_CLEAR_MAX_DC (150)
/* Pack OV / UV (firmware monitoring of the BQ76952 stack voltage 0x34, 10 mV units). */
#define BMS_THR_PACK_OV_MIN_10MV   (1200u)  /* 12.00 V (3S x 4.00 V)                 */
#define BMS_THR_PACK_OV_MAX_10MV   (7200u)  /* 72.00 V (> 16S x 4.40 V = 70.40 V)    */
#define BMS_THR_PACK_UV_MIN_10MV   (750u)   /* 7.50 V  (3S x 2.50 V)                 */
#define BMS_THR_PACK_UV_MAX_10MV   (6300u)  /* 63.00 V (14S x 4.50 V)                */
#define BMS_THR_PACK_HYST_MAX_10MV (1500u)  /* <= 15.00 V hysteresis                 */
#define BMS_THR_PACK_DELAY_MAX_MS  (60000u) /* 10..60000 ms                          */

/* Overcurrent: 10 mA units; AFE delays of 3.3 ms steps. */
#define BMS_THR_OC_MIN_10MA     (500u)
#define BMS_THR_OC_MAX_10MA     (32700u)
#define BMS_THR_OC_DELAY_MIN_MS (3u)
#define BMS_THR_OC_DELAY_MAX_MS (419u)

/* Shutdown voltage: 0 (off) or this range, and at least the gap under the undervoltage trip. */
#define BMS_THR_SHUTDOWN_MIN_MV (2000u)
#define BMS_THR_SHUTDOWN_GAP_MV (50u)

/* Overtemperature and undertemperature detect and recovery times, whole seconds (one byte in 0xB5). */
#define BMS_THR_TEMP_MIN_S     (1u)
#define BMS_THR_TEMP_MAX_S     (250u)
#define BMS_THR_TEMP_DEFAULT_S (10u)

#define BMS_THR_V1_SIZE   (24u) /* V1/V2 payload: fields 0..11             */
#define BMS_THR_PACK_SIZE (12u) /* V3 payload: V1 plus the six Pack fields */
#define BMS_THR_V4_SIZE   (48u) /* V4 payload: up to the Pack fields       */
#define BMS_THR_V5_SIZE   (50u) /* V5 payload: with shutdownMv, firmware 0.6.56 */

typedef struct
{
    uint16_t version;
    uint16_t length; /**< 24 bytes in V1 records. */
    uint8_t  values[BMS_THR_V1_SIZE];
    uint16_t crc;
} Bms_ThrRecordV1;

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Populate caller BmsThresholds structure with factory-safe lithium limits.
 *
 * @param[out] out  Caller threshold buffer (from BmsThresholds_Load or BLE 0x12).
 */
void BmsThresholds_Defaults(BmsThresholds *out)
{
    /* Reject NULL pointer cleanly without touching memory. */
    if (out == NULL)
    {
        return;
    }

    (void)memset(out, 0, sizeof(*out));

    /* Apply proven production pack limits (mV, ms, 0.1 degC). */
    out->covTripMv = 4400u;
    out->covClearMv = 4350u;
    out->cuvTripMv = 2800u;
    out->cuvClearMv = 3000u;
    out->covDelayMs = 6700u; /* max BQ76952 hardware COV delay (~6.7 s) */
    out->cuvDelayMs = 6700u; /* max BQ76952 hardware CUV delay (~6.7 s) */
    out->fullChargeMv = 4200u;
    out->otTripDc = 600;
    out->otClearDc = 550;
    out->utTripDc = 0;
    out->utClearDc = 50;
    out->cellMap = BMS_THRESHOLDS_CELL_MAP;
    out->occTrip10mA  = 3500u;  /* 35 A charge              */
    out->occDelayMs   = 419u;
    out->ocd1Trip10mA = 11000u; /* 110 A discharge          */
    out->ocd1DelayMs  = 419u;
    out->ocd2Trip10mA = 16500u; /* 165 A, fast              */
    out->ocd2DelayMs  = 7u;
    /* The cell COV/CUV defaults times the cells, in 10 mV. */
    out->packOvTrip10mV = (uint16_t)(440u * BMS_BOARD_CELLS);
    out->packOvClear10mV = (uint16_t)(435u * BMS_BOARD_CELLS);
    out->packUvTrip10mV = (uint16_t)(280u * BMS_BOARD_CELLS);
    out->packUvClear10mV = (uint16_t)(300u * BMS_BOARD_CELLS);
    out->packOvDelayMs = 6700u;
    out->packUvDelayMs = 6700u;
    out->shutdownMv = 0u; /* off until someone sets it: the board must be able to wake up again */
    out->otDetectS = BMS_THR_TEMP_DEFAULT_S;
    out->otRecoveryS = BMS_THR_TEMP_DEFAULT_S;
    out->utDetectS = BMS_THR_TEMP_DEFAULT_S;
    out->utRecoveryS = BMS_THR_TEMP_DEFAULT_S;
}

static uint16_t thr_oldTempS = BMS_THR_TEMP_DEFAULT_S;

void BmsThresholds_SetOldTempDelay(uint16_t delayMs)
{
    uint16_t seconds = (uint16_t)(((uint32_t)delayMs + 500u) / 1000u);

    thr_oldTempS = (seconds < BMS_THR_TEMP_MIN_S) ? BMS_THR_TEMP_MIN_S : seconds; /* at most 65 s */
}

/** @brief Values from before the four times existed: the old common delay goes on. */
static void Thr_OldTempTimes(BmsThresholds *t)
{
    t->otDetectS   = thr_oldTempS;
    t->otRecoveryS = thr_oldTempS;
    t->utDetectS   = thr_oldTempS;
    t->utRecoveryS = thr_oldTempS;
}

static bool Thr_TempTimeOk(uint16_t seconds)
{
    return (seconds >= BMS_THR_TEMP_MIN_S) && (seconds <= BMS_THR_TEMP_MAX_S);
}

/** @brief True for a cell map this board can have. */
static bool Thr_CellMapOk(uint16_t map)
{
#if BMS_BOARD_CELL_MAP_FIXED
    /* The PCB shorts the unused inputs. Never enable them or omit a wired cell via BLE. */
    return map == BMS_THRESHOLDS_CELL_MAP;
#else
    uint8_t cells = 0u;
    uint8_t i;

    for (i = 0u; i < 16u; i++)
    {
        cells = (uint8_t)(cells + ((map >> i) & 1u));
    }

    /* The BQ76952 needs VC1, VC2 and VC16, and three cells. */
    return ((map & 0x8003u) == 0x8003u) && (cells >= 3u);
#endif
}

static bool Thr_OverCurrentOk(uint16_t trip10mA, uint16_t delayMs)
{
    return (trip10mA >= BMS_THR_OC_MIN_10MA) && (trip10mA <= BMS_THR_OC_MAX_10MA) &&
           (delayMs >= BMS_THR_OC_DELAY_MIN_MS) && (delayMs <= BMS_THR_OC_DELAY_MAX_MS);
}

/**
 * @brief Validate every field range, trip/clear ordering, and AFE hardware constraints.
 *
 * @param[in] t  Candidate threshold structure (from NVM, defaults, or BLE 0x11 write).
 *
 * @return true if every threshold and hysteresis is safe for BQ76952 programming.
 */
bool BmsThresholds_Valid(const BmsThresholds *t)
{
    if (t == NULL)
    {
        return false;
    }

    /* Both trips must fit the supported voltage range before computing recovery offsets. */
    if ((t->covTripMv < BMS_THR_COV_MIN_MV) || (t->covTripMv > BMS_THR_COV_MAX_MV) ||
        (t->cuvTripMv < BMS_THR_CUV_MIN_MV) || (t->cuvTripMv > BMS_THR_CUV_MAX_MV))
    {
        return false;
    }

    /* Recovery stays inside 2000..4500 mV on the safe side of its trip. */
    if ((t->covClearMv < BMS_THR_COV_MIN_MV) || (t->covClearMv >= t->covTripMv) ||
        ((uint32_t)t->covTripMv - t->covClearMv > BMS_THR_HYST_MAX_MV) ||
        (t->cuvClearMv <= t->cuvTripMv) || (t->cuvClearMv > BMS_THR_CUV_MAX_MV) ||
        ((uint32_t)t->cuvClearMv - t->cuvTripMv > BMS_THR_HYST_MAX_MV))
    {
        return false;
    }

    /* Keep UV/OV recovery bands ordered; allow any fullChargeMv in 2000..4500 mV without blocking COV/CUV tests. */
    if ((t->cuvClearMv >= t->covClearMv) ||
        (t->fullChargeMv < BMS_THR_CUV_MIN_MV) || (t->fullChargeMv > BMS_THR_COV_MAX_MV))
    {
        return false;
    }

    /* Reject values outside the supported delay range before encoding AFE timer units. */
    if ((t->covDelayMs < BMS_THR_DELAY_MIN_MS) || (t->covDelayMs > BMS_THR_DELAY_MAX_MS) ||
        (t->cuvDelayMs < BMS_THR_DELAY_MIN_MS) || (t->cuvDelayMs > BMS_THR_DELAY_MAX_MS))
    {
        return false;
    }

    /* Signed deci-degree thresholds must leave a recovery band on both sides. */
    if ((t->otTripDc < BMS_THR_OT_MIN_DC) || (t->otTripDc > BMS_THR_OT_MAX_DC) ||
        (t->otClearDc < BMS_THR_OT_CLEAR_MIN_DC) || (t->otClearDc >= t->otTripDc) ||
        (t->utTripDc < BMS_THR_UT_MIN_DC) || (t->utTripDc > BMS_THR_UT_MAX_DC) ||
        (t->utClearDc > BMS_THR_UT_CLEAR_MAX_DC) || (t->utClearDc <= t->utTripDc))
    {
        return false;
    }

    /* Pack OV/UV trips, non-overlapping recovery windows, and delays (ms). */
    if ((t->packOvTrip10mV < BMS_THR_PACK_OV_MIN_10MV) || (t->packOvTrip10mV > BMS_THR_PACK_OV_MAX_10MV) ||
        (t->packUvTrip10mV < BMS_THR_PACK_UV_MIN_10MV) || (t->packUvTrip10mV > BMS_THR_PACK_UV_MAX_10MV))
    {
        return false;
    }

    if ((t->packOvClear10mV >= t->packOvTrip10mV) ||
        ((uint32_t)t->packOvTrip10mV - t->packOvClear10mV > BMS_THR_PACK_HYST_MAX_10MV) ||
        (t->packUvClear10mV <= t->packUvTrip10mV) ||
        ((uint32_t)t->packUvClear10mV - t->packUvTrip10mV > BMS_THR_PACK_HYST_MAX_10MV) ||
        (t->packUvClear10mV >= t->packOvClear10mV))
    {
        return false;
    }

    if ((t->packOvDelayMs < BMS_THR_DELAY_MIN_MS) || (t->packOvDelayMs > BMS_THR_PACK_DELAY_MAX_MS) ||
        (t->packUvDelayMs < BMS_THR_DELAY_MIN_MS) || (t->packUvDelayMs > BMS_THR_PACK_DELAY_MAX_MS))
    {
        return false;
    }

    if ((Thr_TempTimeOk(t->otDetectS) == false) || (Thr_TempTimeOk(t->otRecoveryS) == false) ||
        (Thr_TempTimeOk(t->utDetectS) == false) || (Thr_TempTimeOk(t->utRecoveryS) == false))
    {
        return false;
    }

    if ((t->shutdownMv != 0u) && ((t->shutdownMv < BMS_THR_SHUTDOWN_MIN_MV) ||
                                  ((uint32_t)t->shutdownMv + BMS_THR_SHUTDOWN_GAP_MV > t->cuvTripMv)))
    {
        return false;
    }

    /* Overcurrent: the fast discharge level is the higher one, and not slower. */
    if ((Thr_OverCurrentOk(t->occTrip10mA, t->occDelayMs) == false) ||
        (Thr_OverCurrentOk(t->ocd1Trip10mA, t->ocd1DelayMs) == false) ||
        (Thr_OverCurrentOk(t->ocd2Trip10mA, t->ocd2DelayMs) == false) ||
        (t->ocd2Trip10mA < t->ocd1Trip10mA) || (t->ocd2DelayMs > t->ocd1DelayMs))
    {
        return false;
    }

    return Thr_CellMapOk(t->cellMap);
}

#if defined(__ti__) || defined(__TI_COMPILER_VERSION__)
/**
 * @brief Compute 16-bit CRC-16/CCITT-FALSE checksum shared across target storage modules.
 *
 * @param[in] data    Input byte buffer to checksum.
 * @param[in] length  Number of bytes to process.
 *
 * @return 16-bit CRC-16/CCITT-FALSE value (0 if @p data is NULL).
 */
uint16_t BmsCrc16(const void *data, size_t length)
{
    const uint8_t *bms_bytes = (const uint8_t *)data;
    /* CRC-16/CCITT-FALSE seed; polynomial 0x1021, MSB first, no final XOR. */
    uint16_t bms_crc = 0xFFFFu;
    size_t   bms_index;
    uint8_t  bms_bit;

    if (data == NULL)
    {
        return 0u;
    }

    /* Fold every payload byte MSB-first so thresholds, config, usage, and fault logs share one loop. */
    for (bms_index = 0u; bms_index < length; bms_index++)
    {
        bms_crc = (uint16_t)(bms_crc ^ ((uint16_t)bms_bytes[bms_index] << 8));
        for (bms_bit = 0u; bms_bit < 8u; bms_bit++)
        {
            bms_crc = ((bms_crc & 0x8000u) != 0u) ? (uint16_t)((bms_crc << 1) ^ 0x1021u) : (uint16_t)(bms_crc << 1);
        }
    }

    return bms_crc;
}
#endif

/**
 * @brief Compute 16-bit CCITT CRC over all of @p t for NV checks & 0xA3 telemetry.
 */
uint16_t BmsThresholds_Crc(const BmsThresholds *t)
{
    return BmsCrc16(t, sizeof(*t));
}

_Static_assert(offsetof(BmsThresholds, packOvTrip10mV) == 36u, "threshold record payload");
_Static_assert(offsetof(BmsThresholds, shutdownMv) == BMS_THR_V4_SIZE, "threshold record payload");
_Static_assert(offsetof(BmsThresholds, otDetectS) == BMS_THR_V5_SIZE, "threshold record payload");
_Static_assert(sizeof(BmsThresholds) == 58u, "threshold record payload");
_Static_assert(sizeof(Bms_ThrRecordV1) == 30u, "version 1 record layout");

/* Keep ID +0 readable for installed V1 images; +1 is the usage record. */
#define SLOT_FIRST   BMS_NV_THRESHOLDS_A
#define SLOT_COUNT   2u
#define SLOT_VERSION 6u /* 2: fields 0..11, 3: with Pack OV/UV, 4: with overcurrent, 5: with shutdownMv,
                         * 6: with the four temperature times */
_Static_assert(SLOT_FIRST + SLOT_COUNT - 1u <= BLE_NVID_CUST_END, "threshold NV IDs");

typedef struct
{
    uint16_t version;
    uint16_t sequence;
    uint8_t  values[BMS_THR_V1_SIZE];
    uint16_t crc;
} ThresholdSlotV2;

typedef struct
{
    uint16_t version;
    uint16_t sequence;
    uint8_t  values[BMS_THR_V1_SIZE];
    uint8_t  pack[BMS_THR_PACK_SIZE];
    uint16_t crc;
} ThresholdSlotV3;

typedef struct
{
    uint16_t version;
    uint16_t sequence;
    uint8_t  values[BMS_THR_V4_SIZE];
    uint16_t crc;
} ThresholdSlotV4;

typedef struct
{
    uint16_t version;
    uint16_t sequence;
    uint8_t  values[BMS_THR_V5_SIZE];
    uint16_t crc;
} ThresholdSlotV5;

typedef struct
{
    uint16_t version;
    uint16_t sequence;
    BmsThresholds values;
    uint16_t crc;
} ThresholdSlot;

_Static_assert(sizeof(ThresholdSlotV2) == 30u && offsetof(ThresholdSlotV2, crc) == 28u, "threshold v2 slot ABI");
_Static_assert(sizeof(ThresholdSlotV3) == 42u && offsetof(ThresholdSlotV3, crc) == 40u, "threshold v3 slot ABI");
_Static_assert(sizeof(ThresholdSlotV4) == 54u && offsetof(ThresholdSlotV4, crc) == 52u, "threshold v4 slot ABI");
_Static_assert(sizeof(ThresholdSlotV5) == 56u && offsetof(ThresholdSlotV5, crc) == 54u, "threshold v5 slot ABI");
_Static_assert(sizeof(ThresholdSlot) == 64u && offsetof(ThresholdSlot, crc) == 62u, "threshold v6 slot ABI");

typedef struct
{
    ThresholdSlot latest;
    uint8_t next;
    bool valid;
    bool upgraded;
    bool readError;
    uint8_t damaged;
} SlotSelection;

/**
 * @brief Read one slot; an older record (V2..V5) is converted, its new fields at their defaults.
 *
 * NV checks the length on a read, so each format is read with its own size.
 */
static int ReadSlot(uint8_t slot, ThresholdSlot *record, bool *upgraded)
{
    union
    {
        ThresholdSlotV5 v5;
        ThresholdSlotV4 v4;
        ThresholdSlotV3 v3;
        ThresholdSlotV2 v2;
    } old;
    int rc = osal_snv_read(SLOT_FIRST + slot, sizeof(*record), record);
    int rc5;
    int rc4 = -1;
    int rc3 = -1;
    int rc2 = -1;

    *upgraded = false;
    if ((rc == NVINTF_NOTFOUND) || ((rc == SUCCESS) && ((record->version < 2u) || (record->version > 5u))))
    {
        return rc;
    }

    rc5 = osal_snv_read(SLOT_FIRST + slot, sizeof(old.v5), &old.v5);
    if ((rc5 == SUCCESS) && (old.v5.version == 5u) &&
        (old.v5.crc == BmsCrc16(&old.v5, offsetof(ThresholdSlotV5, crc))))
    {
        BmsThresholds_Defaults(&record->values);
        memcpy(&record->values, old.v5.values, sizeof(old.v5.values));
        record->sequence = old.v5.sequence;
        *upgraded = true;
    }
    else if (((rc4 = osal_snv_read(SLOT_FIRST + slot, sizeof(old.v4), &old.v4)) == SUCCESS) && (old.v4.version == 4u) &&
             (old.v4.crc == BmsCrc16(&old.v4, offsetof(ThresholdSlotV4, crc))))
    {
        BmsThresholds_Defaults(&record->values);
        memcpy(&record->values, old.v4.values, sizeof(old.v4.values));
        record->sequence = old.v4.sequence;
        *upgraded = true;
    }
    else if (((rc3 = osal_snv_read(SLOT_FIRST + slot, sizeof(old.v3), &old.v3)) == SUCCESS) && (old.v3.version == 3u) &&
             (old.v3.crc == BmsCrc16(&old.v3, offsetof(ThresholdSlotV3, crc))))
    {
        BmsThresholds_Defaults(&record->values);
        memcpy(&record->values, old.v3.values, sizeof(old.v3.values));
        memcpy(&record->values.packOvTrip10mV, old.v3.pack, sizeof(old.v3.pack));
        if (BmsThresholds_Valid(&record->values) == false)
        {
            /* The old current builds (VWL_Curr) kept their overcurrent limits in the same place. */
            BmsThresholds_Defaults(&record->values);
            memcpy(&record->values, old.v3.values, sizeof(old.v3.values));
            memcpy(&record->values.occTrip10mA, old.v3.pack, sizeof(old.v3.pack));
        }
        record->sequence = old.v3.sequence;
        *upgraded = true;
    }
    else if (((rc2 = osal_snv_read(SLOT_FIRST + slot, sizeof(old.v2), &old.v2)) == SUCCESS) && (old.v2.version == 2u) &&
             (old.v2.crc == BmsCrc16(&old.v2, offsetof(ThresholdSlotV2, crc))))
    {
        BmsThresholds_Defaults(&record->values);
        memcpy(&record->values, old.v2.values, sizeof(old.v2.values));
        record->sequence = old.v2.sequence;
        *upgraded = true;
    }
    else if ((rc5 == SUCCESS) || (rc4 == SUCCESS) || (rc3 == SUCCESS) || (rc2 == SUCCESS))
    {
        record->crc = (uint16_t)~BmsCrc16(record, offsetof(ThresholdSlot, crc)); /* an old record, damaged */
        return SUCCESS;
    }
    else
    {
        return rc; /* unreadable */
    }

    Thr_OldTempTimes(&record->values);
    record->version = SLOT_VERSION;
    record->crc     = BmsCrc16(record, offsetof(ThresholdSlot, crc));
    return SUCCESS;
}

/**
 * @brief Scan both redundant NVOCMP threshold slots (A/B) and pick newest valid copy + next write slot.
 *
 * @param[out] selection  Destination summary holding latest copy, next slot index, and error flags.
 */
static void SelectSlots(SlotSelection *selection)
{
    ThresholdSlot record;
    uint8_t i;
    memset(selection, 0, sizeof(*selection));
    for (i = 0; i < SLOT_COUNT; i++)
    {
        bool upgraded;
        int rc = ReadSlot(i, &record, &upgraded);
        /* A missing slot is available; a driver read error makes overwriting unsafe. */
        if (rc == NVINTF_NOTFOUND)
        {
            continue;
        }
        if (rc != SUCCESS)
        {
            selection->readError = true;
            continue;
        }
        /* A torn or damaged record cannot establish which generation is current. */
        if (record.crc != BmsCrc16(&record, offsetof(ThresholdSlot, crc)))
        {
            selection->damaged++;
            /* If the other slot is empty, leave this one intact during recovery. */
            if (!selection->valid)
            {
                selection->next = (uint8_t)(1u - i);
            }
            continue;
        }
        /* Preserve an unrecognized format for a reader that understands its version. */
        if (record.version != SLOT_VERSION)
        {
            selection->readError = true;
            continue;
        }
        /* A valid record from another harness is not an NV read error. Leave it
         * alone on boot and allow an explicit save to use the alternate slot. */
        if (Thr_CellMapOk(record.values.cellMap) == false)
        {
            if (!selection->valid)
            {
                selection->next = (uint8_t)(1u - i);
            }
            continue;
        }
        /* A valid checksum alone cannot establish that the protection values are usable. */
        if (!BmsThresholds_Valid(&record.values))
        {
            selection->readError = true;
            continue;
        }
        if (selection->valid)
        {
            uint16_t delta = (uint16_t)(record.sequence - selection->latest.sequence);
            /* The two slots should be neighboring generations, including across 16-bit wrap. */
            if (delta != 1u && delta != UINT16_MAX)
            {
                /* Valid CRCs but contradictory history: no safe choice to overwrite. */
                selection->readError = true;
            }
        }
        if (!selection->valid || (uint16_t)(record.sequence - selection->latest.sequence) == 1u)
        {
            selection->latest   = record;
            selection->valid    = true;
            selection->upgraded = upgraded;
            selection->next     = (uint8_t)(1u - i);
        }
    }
}

/**
 * @brief Read legacy V1 single-slot thresholds (ID +0) for seamless firmware upgrades.
 *
 * @param[out] out  Caller threshold structure populated when legacy record validates.
 *
 * @return SUCCESS if valid V1 record loaded; NVINTF_NOTFOUND, SNV error, or -1 if invalid.
 */
static int ReadLegacy(BmsThresholds *out)
{
    Bms_ThrRecordV1 record;
    BmsThresholds   migrated;
    /* Read original single-slot customer ID +0 written by older firmware releases. */
    int rc = osal_snv_read(BMS_THR_NV_ID, sizeof(record), &record);
    if (rc != SUCCESS)
    {
        return rc;
    }
    /* Accept only if version, payload length, CRC16, and value range checks all pass. */
    if (record.version != 1u || record.length != BMS_THR_V1_SIZE ||
        record.crc != BmsCrc16(record.values, BMS_THR_V1_SIZE))
    {
        return -1;
    }
    BmsThresholds_Defaults(&migrated);
    memcpy(&migrated, record.values, BMS_THR_V1_SIZE);
    Thr_OldTempTimes(&migrated);
    if (Thr_CellMapOk(migrated.cellMap) == false)
    {
        return NVINTF_NOTFOUND; /* legacy item belongs to another board */
    }
    if (!BmsThresholds_Valid(&migrated))
    {
        return -1;
    }
    *out = migrated;
    return SUCCESS;
}

/**
 * @brief Validate and write thresholds into the alternate NVOCMP slot with read-back verification.
 *
 * @param[in] t  Validated threshold structure passed from BLE command 0x11/0x12.
 *
 * @return true if stored and verified (or already equal on flash); false on invalid input or flash error.
 */
bool BmsThresholds_Save(const BmsThresholds *t)
{
    SlotSelection selection;
    ThresholdSlot next, verified;
    /* Refuse out-of-range parameters before touching flash. */
    if (!BmsThresholds_Valid(t))
    {
        return false;
    }
    /* Locate newest active generation and alternate inactive slot index. */
    SelectSlots(&selection);
    /* Preserve the existing evidence when neither slot gives a safe write destination. */
    if (selection.readError || selection.damaged == SLOT_COUNT)
    {
        return false;
    }
    if (selection.valid)
    {
        /* An unchanged value is already persistent; avoid a flash write (a migrated record upgrades on save). */
        if (!selection.upgraded && (memcmp(t, &selection.latest.values, sizeof(*t)) == 0))
        {
            return true;
        }
    }
    else
    {
        /* Check legacy slot before writing if dual slots are empty; avoid redundant write. */
        BmsThresholds legacy;
        int rc = ReadLegacy(&legacy);
        if (rc == SUCCESS && memcmp(t, &legacy, sizeof(*t)) == 0)
        {
            return true;
        }
        if (rc != NVINTF_NOTFOUND && rc != SUCCESS)
        {
            return false;
        }
    }
    /* Bump sequence generation and wrap ThresholdSlot with CRC16 before writing inactive slot. */
    next.version = SLOT_VERSION;
    next.sequence = selection.valid ? (uint16_t)(selection.latest.sequence + 1u) : 0u;
    next.values = *t;
    next.crc = BmsCrc16(&next, offsetof(ThresholdSlot, crc));
    /* Write the alternate item first, then read back and compare the complete record. */
    if (osal_snv_write(SLOT_FIRST + selection.next, sizeof(next), &next) != SUCCESS)
    {
        return false;
    }
    return osal_snv_read(SLOT_FIRST + selection.next, sizeof(verified), &verified) == SUCCESS &&
           memcmp(&next, &verified, sizeof(next)) == 0;
}

/**
 * @brief Load active protection thresholds at boot from dual NV slots, legacy slot, or RAM defaults.
 *
 * @param[out] out  Caller BmsThresholds buffer (from app_main.c App_InitPersistentStorage).
 *
 * @return BMS_THRESHOLDS_FROM_NVM, BMS_THRESHOLDS_FROM_DEFAULTS, or BMS_THRESHOLDS_FROM_NONE.
 */
BmsThresholds_Source BmsThresholds_Load(BmsThresholds *out)
{
    SlotSelection selection;
    if (out == NULL)
    {
        return BMS_THRESHOLDS_FROM_NONE;
    }
    /* Try newest valid alternating V2 slot first, falling back to legacy V1, then compile defaults. */
    SelectSlots(&selection);
    if (selection.valid)
    {
        *out = selection.latest.values;
        return BMS_THRESHOLDS_FROM_NVM;
    }
    /* Migrate legacy single-slot NV record if V2 slots are empty or corrupt. */
    if (ReadLegacy(out) == SUCCESS)
    {
        return BMS_THRESHOLDS_FROM_NVM;
    }
    /* Fall back cleanly to factory defaults so BMS protection always has valid thresholds. */
    BmsThresholds_Defaults(out);
    Thr_OldTempTimes(out);
    return BMS_THRESHOLDS_FROM_DEFAULTS;
}
