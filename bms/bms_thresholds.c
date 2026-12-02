/**
 * @file  bms_thresholds.c
 * @brief Protection thresholds: defaults, range checks and the NVM record.
 * @see   bms_thresholds.h
 */
#include "bms_thresholds.h"

#include <stddef.h>
#include <string.h>

#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

/*============================================================================*/
/*                                 LIMITS                                     */
/*============================================================================*/

#define BMS_THR_NV_ID          (BLE_NVID_CUST_START)

#define BMS_THR_COV_MIN_MV     (4100u)
#define BMS_THR_COV_MAX_MV     (4400u)
#define BMS_THR_CUV_MIN_MV     (2500u)
#define BMS_THR_CUV_MAX_MV     (3200u)
/* The BQ76952 recovery hysteresis is 2..20 steps of 50.6 mV. */
#define BMS_THR_HYST_MAX_MV    (1012u)
/* COV/CUV delay: TRM 13.6.1.2, 3.3 ms units with a 6.6 ms offset, codes 1..2047 = 10..6762 ms. */
#define BMS_THR_DELAY_MIN_MS   (10u)
#define BMS_THR_DELAY_MAX_MS   (6700u)
#define BMS_THR_OT_MIN_DC      (450)
#define BMS_THR_OT_MAX_DC      (850)
#define BMS_THR_OT_CLEAR_MIN_DC (350)
#define BMS_THR_UT_MIN_DC      (-200)
#define BMS_THR_UT_MAX_DC      (100)
#define BMS_THR_UT_CLEAR_MAX_DC (150)
/* VC1, VC2 and VC16 always carry a cell on the BQ76952. */
#define BMS_THR_CELL_MAP_REQUIRED (0x8003u)

typedef struct
{
    uint16_t version;
    uint16_t length; /**< sizeof(BmsThresholds) when written. */
    BmsThresholds values;
    uint16_t crc;    /**< BmsThresholds_Crc(values). */
} Bms_ThrRecord;

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

static uint8_t Bms_Thr_BitCount(uint16_t bms_value)
{
    uint8_t bms_count = 0u;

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

void BmsThresholds_Defaults(BmsThresholds *out)
{
    if (out == NULL)
    {
        return;
    }

    (void)memset(out, 0, sizeof(*out));

    /* The earlier firmware's values (bms_config.c, proven on this pack). */
    out->covTripMv = 4250u;
    out->covClearMv = 4210u;
    out->cuvTripMv = 2800u;
    out->cuvClearMv = 3000u;
    out->covDelayMs = 250u;
    out->cuvDelayMs = 250u;
    out->fullChargeMv = 4200u;
    out->otTripDc = 600;
    out->otClearDc = 550;
    out->utTripDc = 0;
    out->utClearDc = 50;
    out->cellMap = BMS_THRESHOLDS_CELL_MAP_14S;
}

bool BmsThresholds_Valid(const BmsThresholds *t)
{
    if (t == NULL)
    {
        return false;
    }

    if ((t->covTripMv < BMS_THR_COV_MIN_MV) || (t->covTripMv > BMS_THR_COV_MAX_MV) ||
        (t->cuvTripMv < BMS_THR_CUV_MIN_MV) || (t->cuvTripMv > BMS_THR_CUV_MAX_MV))
    {
        return false;
    }

    /* Recovery on the safe side of the trip, within the hysteresis the AFE offers. */
    if ((t->covClearMv >= t->covTripMv) || ((uint32_t)t->covTripMv - t->covClearMv > BMS_THR_HYST_MAX_MV) ||
        (t->cuvClearMv <= t->cuvTripMv) || ((uint32_t)t->cuvClearMv - t->cuvTripMv > BMS_THR_HYST_MAX_MV))
    {
        return false;
    }

    if ((t->cuvClearMv >= t->covClearMv) || (t->fullChargeMv <= t->cuvClearMv) ||
        (t->fullChargeMv > t->covTripMv))
    {
        return false;
    }

    if ((t->covDelayMs < BMS_THR_DELAY_MIN_MS) || (t->covDelayMs > BMS_THR_DELAY_MAX_MS) ||
        (t->cuvDelayMs < BMS_THR_DELAY_MIN_MS) || (t->cuvDelayMs > BMS_THR_DELAY_MAX_MS))
    {
        return false;
    }

    if ((t->otTripDc < BMS_THR_OT_MIN_DC) || (t->otTripDc > BMS_THR_OT_MAX_DC) ||
        (t->otClearDc < BMS_THR_OT_CLEAR_MIN_DC) || (t->otClearDc >= t->otTripDc) ||
        (t->utTripDc < BMS_THR_UT_MIN_DC) || (t->utTripDc > BMS_THR_UT_MAX_DC) ||
        (t->utClearDc > BMS_THR_UT_CLEAR_MAX_DC) || (t->utClearDc <= t->utTripDc))
    {
        return false;
    }

    if (((t->cellMap & BMS_THR_CELL_MAP_REQUIRED) != BMS_THR_CELL_MAP_REQUIRED) ||
        (Bms_Thr_BitCount(t->cellMap) < 3u))
    {
        return false;
    }

    return true;
}

uint16_t BmsThresholds_Crc(const BmsThresholds *t)
{
    const uint8_t *bms_bytes = (const uint8_t *)t;
    uint16_t bms_crc = 0xFFFFu;
    size_t bms_index;
    uint8_t bms_bit;

    if (t == NULL)
    {
        return 0u;
    }

    for (bms_index = 0u; bms_index < sizeof(*t); bms_index++)
    {
        bms_crc = (uint16_t)(bms_crc ^ ((uint16_t)bms_bytes[bms_index] << 8));

        for (bms_bit = 0u; bms_bit < 8u; bms_bit++)
        {
            bms_crc = ((bms_crc & 0x8000u) != 0u) ? (uint16_t)((bms_crc << 1) ^ 0x1021u) : (uint16_t)(bms_crc << 1);
        }
    }

    return bms_crc;
}

_Static_assert(sizeof(BmsThresholds) == 24u, "threshold record payload");
_Static_assert(sizeof(Bms_ThrRecord) == 30u, "version 1 record layout");

bool BmsThresholds_Save(const BmsThresholds *t)
{
    Bms_ThrRecord bms_record;

    if (BmsThresholds_Valid(t) == false)
    {
        return false;
    }

    if ((BmsThresholds_Load(&bms_record.values) == BMS_THRESHOLDS_FROM_NVM) &&
        (memcmp(t, &bms_record.values, sizeof(*t)) == 0))
    {
        return true;
    }

    bms_record.version = BMS_THRESHOLDS_VERSION;
    bms_record.length = (uint16_t)sizeof(BmsThresholds);
    bms_record.values = *t;
    bms_record.crc = BmsThresholds_Crc(t);

    return (osal_snv_write(BMS_THR_NV_ID, (osalSnvLen_t)sizeof(bms_record), &bms_record) == SUCCESS);
}

BmsThresholds_Source BmsThresholds_Load(BmsThresholds *out)
{
    Bms_ThrRecord bms_record;
    bool bms_ok;

    if (out == NULL)
    {
        return BMS_THRESHOLDS_FROM_NONE;
    }

    (void)memset(&bms_record, 0, sizeof(bms_record));

    bms_ok = (osal_snv_read(BMS_THR_NV_ID, (osalSnvLen_t)sizeof(bms_record), &bms_record) == SUCCESS) &&
             (bms_record.version == BMS_THRESHOLDS_VERSION) &&
             (bms_record.length == (uint16_t)sizeof(BmsThresholds)) &&
             (bms_record.crc == BmsThresholds_Crc(&bms_record.values)) &&
             (BmsThresholds_Valid(&bms_record.values) == true);

    if (bms_ok == true)
    {
        *out = bms_record.values;
        return BMS_THRESHOLDS_FROM_NVM;
    }

    BmsThresholds_Defaults(out);

    return BMS_THRESHOLDS_FROM_DEFAULTS;
}
