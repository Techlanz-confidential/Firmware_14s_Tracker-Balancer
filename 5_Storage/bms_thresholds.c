/**
 * @file  bms_thresholds.c
 * @brief Protection thresholds: defaults, range checks and the NVM record.
 * @see   bms_thresholds.h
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
/* Software exact 1 mV hysteresis covers any pair inside 2000..4500 mV. */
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
/* Pack OV / UV (firmware stack voltage monitoring via BQ76952 Stack Voltage 0x34, 10 mV units). */
#define BMS_THR_PACK_OV_MIN_10MV   (1200u)  /* 12.00 V (3S x 4.00 V)                 */
#define BMS_THR_PACK_OV_MAX_10MV   (7200u)  /* 72.00 V (> 16S x 4.40 V = 70.40 V)    */
#define BMS_THR_PACK_UV_MIN_10MV   (750u)   /* 7.50 V  (3S x 2.50 V)                 */
#define BMS_THR_PACK_UV_MAX_10MV   (6300u)  /* 55.00 V (< OV up to 16S)              */
#define BMS_THR_PACK_HYST_MAX_10MV (1500u)  /* <= 15.00 V hysteresis                 */
#define BMS_THR_PACK_DELAY_MAX_MS  (60000u) /* 10..60000 ms                          */
/* VC1, VC2 and VC16 always carry a cell on the BQ76952. */
#define BMS_THR_CELL_MAP_REQUIRED (0x8003u)
/* BQ76952 hardware overcurrent ranges (no SCD): 10 mA units up to 327 A, 3.3 ms delays 1..127. */
#define BMS_THR_OC_CURR_MIN_10MA (500u)
#define BMS_THR_OC_CURR_MAX_10MA (32700u)
#define BMS_THR_OC_DELAY_MIN_MS  (3u)
#define BMS_THR_OC_DELAY_MAX_MS  (419u)

typedef struct
{
    uint16_t covTripMv;
    uint16_t covClearMv;
    uint16_t cuvTripMv;
    uint16_t cuvClearMv;
    uint16_t covDelayMs;
    uint16_t cuvDelayMs;
    uint16_t fullChargeMv;
    int16_t otTripDc;
    int16_t otClearDc;
    int16_t utTripDc;
    int16_t utClearDc;
    uint16_t cellMap;
} BmsThresholdsV2;

typedef struct
{
    uint16_t version;
    uint16_t length; /**< sizeof(BmsThresholdsV2) when written by V1. */
    BmsThresholdsV2 values;
    uint16_t crc; /**< CRC16 over values. */
} Bms_ThrRecord;

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

/**
 * @brief Count set cell channels inside a 16-bit VCell Mode bitmask.
 *
 * @param[in] bms_value  16-bit channel mask passed from BmsThresholds_Valid().
 *
 * @return Number of enabled series cells (0..16).
 */
static uint8_t Bms_Thr_BitCount(uint16_t bms_value)
{
    uint8_t bms_count = 0u;

    /* Each iteration counts one selected VC input and consumes its bit. */
    while (bms_value != 0u)
    {
        bms_count = (uint8_t)(bms_count + (uint8_t)(bms_value & 1u));
        bms_value = (uint16_t)(bms_value >> 1);
    }

    return bms_count;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Populate caller BmsThresholds structure with factory-safe 14S lithium limits.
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

    /* Apply proven production pack limits (mV, ms, 0.1 degC, 14S VC mask 0xCFFF). */
    out->covTripMv = 4250u;
    out->covClearMv = 4210u;
    out->cuvTripMv = 2800u;
    out->cuvClearMv = 3000u;
    out->covDelayMs = 6700u; /* max BQ76952 hardware COV delay (~6.7 s) */
    out->cuvDelayMs = 6700u; /* max BQ76952 hardware CUV delay (~6.7 s) */
    out->fullChargeMv = 4200u;
    out->otTripDc = 600;
    out->otClearDc = 550;
    out->utTripDc = 0;
    out->utClearDc = 50;
    out->cellMap = BMS_THRESHOLDS_CELL_MAP_14S;
    out->occTrip10mA = 3500u;   /* 35.0 A HW OCC backstop */
    out->occDelayMs = 419u;     /* max BQ76952 HW OCC delay (~419 ms) */
    out->ocd1Trip10mA = 11000u; /* 110.0 A HW OCD1        */
    out->ocd1DelayMs = 419u;    /* max BQ76952 HW OCD1 delay (~419 ms)*/
    out->ocd2Trip10mA = 16500u; /* 165.0 A HW OCD2 fast   */
    out->ocd2DelayMs = 7u;      /* ~2 x 3.3 ms fast OCD2  */
    /* 14S pack OV/UV equivalents of cell COV/CUV defaults (4250/4210/2800/3000 mV x 14, 10 mV units). */
    out->packOvTrip10mV = 5950u;
    out->packOvClear10mV = 5894u;
    out->packUvTrip10mV = 3920u;
    out->packUvClear10mV = 4200u;
    out->packOvDelayMs = 6700u;
    out->packUvDelayMs = 6700u;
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

    /* Require the mandatory physical channels and at least three active inputs. */
    if (((t->cellMap & BMS_THR_CELL_MAP_REQUIRED) != BMS_THR_CELL_MAP_REQUIRED) || (Bms_Thr_BitCount(t->cellMap) < 3u))
    {
        return false;
    }

    /* Require valid hardware current protection trips/delays (OCD2 fast >= OCD1, faster/equal delay). */
    if ((t->occTrip10mA < BMS_THR_OC_CURR_MIN_10MA) || (t->occTrip10mA > BMS_THR_OC_CURR_MAX_10MA) ||
        (t->ocd1Trip10mA < BMS_THR_OC_CURR_MIN_10MA) || (t->ocd1Trip10mA > BMS_THR_OC_CURR_MAX_10MA) ||
        (t->ocd2Trip10mA < BMS_THR_OC_CURR_MIN_10MA) || (t->ocd2Trip10mA > BMS_THR_OC_CURR_MAX_10MA) ||
        (t->ocd2Trip10mA < t->ocd1Trip10mA) ||
        (t->occDelayMs < BMS_THR_OC_DELAY_MIN_MS) || (t->occDelayMs > BMS_THR_OC_DELAY_MAX_MS) ||
        (t->ocd1DelayMs < BMS_THR_OC_DELAY_MIN_MS) || (t->ocd1DelayMs > BMS_THR_OC_DELAY_MAX_MS) ||
        (t->ocd2DelayMs < BMS_THR_OC_DELAY_MIN_MS) || (t->ocd2DelayMs > BMS_THR_OC_DELAY_MAX_MS) ||
        (t->ocd2DelayMs > t->ocd1DelayMs))
    {
        return false;
    }

    return true;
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
 * @brief Compute 16-bit CCITT CRC over all 24 bytes of @p t for NV checks & 0xA3 telemetry.
 */
uint16_t BmsThresholds_Crc(const BmsThresholds *t)
{
    return BmsCrc16(t, sizeof(*t));
}

_Static_assert(sizeof(BmsThresholdsV2) == 24u, "v2 threshold record payload");
_Static_assert(offsetof(BmsThresholds, packOvTrip10mV) == 36u, "v3 threshold prefix size");
_Static_assert(sizeof(BmsThresholds) == 48u, "v4 threshold record payload");
_Static_assert(sizeof(Bms_ThrRecord) == 30u, "version 1 record layout");

/* Keep ID +0 readable for installed V1 images; +1 is the usage record. */
#define SLOT_FIRST      BMS_NV_THRESHOLDS_A
#define SLOT_COUNT      2u
#define SLOT_VERSION_V2 2u
#define SLOT_VERSION_V3 3u
#define SLOT_VERSION    4u
_Static_assert(SLOT_FIRST + SLOT_COUNT - 1u <= BLE_NVID_CUST_END, "threshold NV IDs");

typedef struct
{
    uint16_t version;
    uint16_t sequence;
    BmsThresholdsV2 values;
    uint16_t crc;
} ThresholdSlotV2;

typedef struct
{
    uint16_t version;
    uint16_t sequence;
    uint8_t  values[36];
    uint16_t crc;
} ThresholdSlotV3;

typedef struct
{
    uint16_t version;
    uint16_t sequence;
    BmsThresholds values;
    uint16_t crc;
} ThresholdSlot;

_Static_assert(sizeof(ThresholdSlotV2) == 30u && offsetof(ThresholdSlotV2, crc) == 28u, "threshold v2 slot ABI");
_Static_assert(sizeof(ThresholdSlotV3) == 42u && offsetof(ThresholdSlotV3, crc) == 40u, "threshold v3 slot ABI");
_Static_assert(sizeof(ThresholdSlot) == 54u && offsetof(ThresholdSlot, crc) == 52u, "threshold v4 slot ABI");

typedef struct
{
    ThresholdSlot latest;
    uint8_t next;
    bool valid;
    bool upgraded;
    bool readError;
    uint8_t damaged;
} SlotSelection;

static void Thr_FillPackDefaults(BmsThresholds *t)
{
    BmsThresholds def;
    BmsThresholds_Defaults(&def);
    t->packOvTrip10mV  = def.packOvTrip10mV;
    t->packOvClear10mV = def.packOvClear10mV;
    t->packUvTrip10mV  = def.packUvTrip10mV;
    t->packUvClear10mV = def.packUvClear10mV;
    t->packOvDelayMs   = def.packOvDelayMs;
    t->packUvDelayMs   = def.packUvDelayMs;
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
        bool fromLegacy = false;
        /* Read each physical generation (54 B V4) before migrating V3 (42 B) or V2 (30 B). */
        int rc = osal_snv_read(SLOT_FIRST + i, sizeof(record), &record);
        /* A missing slot is available; an older V2 (30 B) or V3 (42 B) slot may fail V4 length check. */
        if (rc == NVINTF_NOTFOUND)
        {
            continue;
        }
        if ((rc != SUCCESS) || (record.version == SLOT_VERSION_V3) || (record.version == SLOT_VERSION_V2))
        {
            ThresholdSlotV3 v3;
            int rc3 = osal_snv_read(SLOT_FIRST + i, sizeof(v3), &v3);
            if ((rc3 == SUCCESS) && (v3.version == SLOT_VERSION_V3))
            {
                if (v3.crc != BmsCrc16(&v3, offsetof(ThresholdSlotV3, crc)))
                {
                    selection->damaged++;
                    if (!selection->valid)
                    {
                        selection->next = (uint8_t)(1u - i);
                    }
                    continue;
                }
                (void)memset(&record, 0, sizeof(record));
                record.version = SLOT_VERSION;
                record.sequence = v3.sequence;
                (void)memcpy(&record.values, v3.values, sizeof(v3.values));
                Thr_FillPackDefaults(&record.values);
                record.crc = BmsCrc16(&record, offsetof(ThresholdSlot, crc));
                rc = SUCCESS;
                fromLegacy = true;
            }
            else
            {
                ThresholdSlotV2 v2;
                int rc2 = osal_snv_read(SLOT_FIRST + i, sizeof(v2), &v2);
                if ((rc2 == SUCCESS) && (v2.version == SLOT_VERSION_V2))
                {
                    if (v2.crc != BmsCrc16(&v2, offsetof(ThresholdSlotV2, crc)))
                    {
                        selection->damaged++;
                        if (!selection->valid)
                        {
                            selection->next = (uint8_t)(1u - i);
                        }
                        continue;
                    }
                    (void)memset(&record, 0, sizeof(record));
                    record.version = SLOT_VERSION;
                    record.sequence = v2.sequence;
                    BmsThresholds_Defaults(&record.values);
                    (void)memcpy(&record.values, &v2.values, sizeof(v2.values));
                    record.crc = BmsCrc16(&record, offsetof(ThresholdSlot, crc));
                    rc = SUCCESS;
                    fromLegacy = true;
                }
                else if (rc != SUCCESS)
                {
                    selection->readError = true;
                    continue;
                }
            }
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
            selection->latest = record;
            selection->valid = true;
            selection->upgraded = fromLegacy;
            selection->next = (uint8_t)(1u - i);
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
    Bms_ThrRecord record;
    /* Read original single-slot customer ID +0 written by older firmware releases. */
    int rc = osal_snv_read(BMS_THR_NV_ID, sizeof(record), &record);
    if (rc != SUCCESS)
    {
        return rc;
    }
    /* Accept only if version, payload length, CRC16, and value range checks all pass. */
    if (record.version != BMS_THRESHOLDS_VERSION || record.length != sizeof(record.values) ||
        record.crc != BmsCrc16(&record.values, sizeof(record.values)))
    {
        return -1;
    }
    BmsThresholds_Defaults(out);
    (void)memcpy(out, &record.values, sizeof(record.values));
    if (!BmsThresholds_Valid(out))
    {
        return -1;
    }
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
        /* An unchanged V4 value is already persistent; V2/V3 migrate cleanly on next save. */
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
    return BMS_THRESHOLDS_FROM_DEFAULTS;
}
