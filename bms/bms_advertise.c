/**
 * @file  bms_advertise.c
 * @brief Pack summary in the advertising data (see bms_advertise.h).
 */
#include "bms_advertise.h"

#include <string.h>

#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

/*============================================================================*/
/*                                 LAYOUT                                     */
/*============================================================================*/

#define ADV_HEADER_LEN      (7u)  /* flags 3 + UUID 4, as SysConfig advData1 */
#define ADV_MANUF_LEN       (4u + BMS_ADV_PAYLOAD_LEN)
#define ADV_PAYLOAD_AT      (ADV_HEADER_LEN + 4u)
#define ADV_SERVICE_UUID    (0xFFF0u)

#define ADV_STATE_MASK      (0x0Fu)
#define ADV_STATE_UNKNOWN   (0x0Fu)
#define ADV_FLAG_FAULT      (1u << 4)
#define ADV_FLAG_REG2_ON    (1u << 5)
#define ADV_FLAG_AFE_DOWN   (1u << 6)
#define ADV_FLAG_MEASURED   (1u << 7)
#define ADV_SOC_UNKNOWN     (0xFFu)
#define ADV_TEMP_UNKNOWN    (0x80u)
#define ADV_CURRENT_NONE    (0x8000u)

/* SDK 9.23 icall_ble_api.h defines GapAdv_abortLoad(...) with ", ##__VA_ARGS__",
 * which this project's strict C99 cannot expand without arguments. Same ICall
 * call, in the form that header uses for its other no-argument functions. */
#if defined(IDX_GapAdv_abortLoad)
#define ADV_ABORT_LOAD()    (icall_directAPI((uint32_t)IDX_GapAdv_abortLoad))
#else
#define ADV_ABORT_LOAD()    GapAdv_abortLoad()
#endif

/* Fault map bits that are states, not faults: SEALED (14) and POR (15). */
#define ADV_FAULT_MASK      (~((1u << 14) | (1u << 15)))

_Static_assert(ADV_HEADER_LEN + ADV_MANUF_LEN == BMS_ADV_DATA_LEN, "advertising data length");
_Static_assert(BMS_ADV_DATA_LEN <= 31u, "legacy advertising data is 31 bytes at most");

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

/* The set's data after the first load. Edited only between prepare and load. */
static uint8_t adv_live[BMS_ADV_DATA_LEN] =
{
    0x02u, GAP_ADTYPE_FLAGS, (uint8_t)(GAP_ADTYPE_FLAGS_BREDR_NOT_SUPPORTED | GAP_ADTYPE_FLAGS_GENERAL),
    0x03u, GAP_ADTYPE_16BIT_MORE, (uint8_t)(ADV_SERVICE_UUID & 0xFFu), (uint8_t)(ADV_SERVICE_UUID >> 8),
    (uint8_t)(ADV_MANUF_LEN - 1u), GAP_ADTYPE_MANUFACTURER_SPECIFIC,
    (uint8_t)(BMS_ADV_COMPANY_ID & 0xFFu), (uint8_t)(BMS_ADV_COMPANY_ID >> 8),
};
static uint8_t adv_stage[BMS_ADV_PAYLOAD_LEN];

/* Scan response: name AD, TX power 0 dBm AD, connection interval 80..104 (x1.25 ms),
 * the same as SysConfig's scanResData1. Edited only between prepare and load. */
#define ADV_SCAN_TAIL_LEN   (9u)
#define ADV_SCAN_MAX        (2u + BMS_ADV_NAME_MAX + ADV_SCAN_TAIL_LEN)
_Static_assert(ADV_SCAN_MAX <= 31u, "legacy scan response is 31 bytes at most");
static uint8_t adv_scan[ADV_SCAN_MAX];
static uint8_t adv_scanLen;
static char adv_name[BMS_ADV_NAME_MAX + 1u];
static bool adv_nameDirty;
static bool adv_slowWanted;
static bool adv_slowApplied;
static uint8_t adv_handle;
static bool adv_attached;
static bool adv_loadedOnce;   /* our buffer is the set's data */
static bool adv_tried;        /* rate limit covers failed attempts too */
static bool adv_dirty;        /* adv_live edited but the load was not accepted */
static uint32_t adv_lastMs;
static BmsAdv_Stats adv_stats;

/*============================================================================*/
/*                                 ENCODER                                    */
/*============================================================================*/

static void Adv_Put16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

/* Deci-degrees to whole degrees, rounded half away from zero, clamped to int8. */
static uint8_t Adv_Degrees(int16_t dc)
{
    int32_t whole = (dc >= 0) ? (((int32_t)dc + 5) / 10) : (((int32_t)dc - 5) / 10);

    whole = (whole > 127) ? 127 : ((whole < -127) ? -127 : whole);

    return (uint8_t)(int8_t)whole;
}

void BmsAdv_Encode(uint8_t out[BMS_ADV_PAYLOAD_LEN], const BmsAfe_Reading *r, uint8_t periphFaults)
{
    uint8_t channel;
    uint8_t flags = 0u;
    uint16_t minMv = 0xFFFFu;
    uint16_t maxMv = 0u;
    int16_t minDc = INT16_MAX;
    int16_t maxDc = INT16_MIN;

    (void)memset(out, 0, BMS_ADV_PAYLOAD_LEN);
    out[0] = BMS_ADV_FORMAT_VERSION;
    out[2] = ADV_SOC_UNKNOWN;
    Adv_Put16(&out[5], ADV_CURRENT_NONE);
    out[7] = ADV_TEMP_UNKNOWN;
    out[8] = ADV_TEMP_UNKNOWN;
    out[15] = periphFaults;

    if (r == NULL)
    {
        out[1] = (uint8_t)(ADV_STATE_UNKNOWN | ADV_FLAG_AFE_DOWN);
        return;
    }

    flags = ADV_FLAG_MEASURED;
    flags |= ((r->activeAfeFaults & ADV_FAULT_MASK) != 0u) ? ADV_FLAG_FAULT : 0u;
    flags |= (r->reg2Live == (uint8_t)BMS_AFE_REG2_LIVE_ON) ? ADV_FLAG_REG2_ON : 0u;
    flags |= (r->state != (uint8_t)BMS_AFE_ST_RUN) ? ADV_FLAG_AFE_DOWN : 0u;
    out[1] = (uint8_t)(((r->model.batteryState < ADV_STATE_UNKNOWN) ? r->model.batteryState : ADV_STATE_UNKNOWN) | flags);
    out[2] = ((r->model.ready != 0u) && (r->model.socPercent <= 100u)) ? r->model.socPercent : ADV_SOC_UNKNOWN;
    Adv_Put16(&out[3], (uint16_t)(((r->stackMv / 10u) > 0xFFFFu) ? 0xFFFFu : (r->stackMv / 10u)));

    if (r->ntcMeasured == true)
    {
        /* Measured pins as telemetry 0xAA mask 0x3D: TS2 (index 1) is disabled. */
        for (channel = 0u; channel < (uint8_t)(sizeof(r->ntcDc) / sizeof(r->ntcDc[0])); channel++)
        {
            if (channel != 1u)
            {
                minDc = (r->ntcDc[channel] < minDc) ? r->ntcDc[channel] : minDc;
                maxDc = (r->ntcDc[channel] > maxDc) ? r->ntcDc[channel] : maxDc;
            }
        }
        out[7] = Adv_Degrees(minDc);
        out[8] = Adv_Degrees(maxDc);
    }

    for (channel = 0u; channel < BMS_AFE_CHANNELS; channel++)
    {
        if ((r->cellMap & (1u << channel)) != 0u)
        {
            uint16_t mv = (r->channelMv[channel] > 0) ? (uint16_t)r->channelMv[channel] : 0u;
            minMv = (mv < minMv) ? mv : minMv;
            maxMv = (mv > maxMv) ? mv : maxMv;
        }
    }

    Adv_Put16(&out[9], (minMv == 0xFFFFu) ? 0u : minMv);
    Adv_Put16(&out[11], maxMv);
    Adv_Put16(&out[13], (uint16_t)r->activeAfeFaults);
}

/*============================================================================*/
/*                                PUBLISHER                                   */
/*============================================================================*/

static void Adv_Count(uint16_t *counter)
{
    if (*counter < 0xFFFFu)
    {
        (*counter)++;
    }
}

static void Adv_Publish(void)
{
    bStatus_t prepared;
    bStatus_t status;

    /* SUCCESS: advertising was on and is now off until the load.
     * bleAlreadyInRequestedMode: it was off; the load leaves it off. */
    prepared = GapAdv_prepareLoadByHandle(adv_handle, GAP_ADV_FREE_OPTION_DONT_FREE);

    if ((prepared != SUCCESS) && (prepared != bleAlreadyInRequestedMode))
    {
        adv_stats.lastStatus = (uint8_t)prepared;
        Adv_Count(&adv_stats.failures);
        return;
    }

    /* The stack no longer reads the buffer: edit, then hand it back. */
    (void)memcpy(&adv_live[ADV_PAYLOAD_AT], adv_stage, BMS_ADV_PAYLOAD_LEN);
    status = GapAdv_loadByHandle(adv_handle, GAP_ADV_DATA_TYPE_ADV, BMS_ADV_DATA_LEN, adv_live);

    if (status == SUCCESS)
    {
        adv_loadedOnce = true;
        adv_dirty = false;
        Adv_Count(&adv_stats.published);
        return;
    }

    /* Never leave a prepare open: it would block the app's own advertising
     * start and stop. Then restore advertising if prepare had stopped it. */
    adv_dirty = true; /* the radio may still send the old bytes: publish again */
    adv_stats.lastStatus = (uint8_t)status;
    Adv_Count(&adv_stats.failures);
    (void)ADV_ABORT_LOAD();

    if (prepared == SUCCESS)
    {
        if (GapAdv_enable(adv_handle, GAP_ADV_ENABLE_OPTIONS_USE_MAX, 0u) == SUCCESS)
        {
            Adv_Count(&adv_stats.reenables);
        }
    }
}

/* Scan response with the staged name. @return false if refused (retried). */
static bool Adv_PublishName(void)
{
    static const uint8_t tail[ADV_SCAN_TAIL_LEN] =
    {
        0x02u, GAP_ADTYPE_POWER_LEVEL, 0x00u,
        0x05u, GAP_ADTYPE_PERIPHERAL_CONN_INTERVAL_RANGE, 80u, 0u, 104u, 0u,
    };
    bStatus_t prepared;
    bStatus_t status;
    uint8_t length = (uint8_t)strlen(adv_name);

    prepared = GapAdv_prepareLoadByHandle(adv_handle, GAP_ADV_FREE_OPTION_DONT_FREE);

    if ((prepared != SUCCESS) && (prepared != bleAlreadyInRequestedMode))
    {
        adv_stats.lastStatus = (uint8_t)prepared;
        Adv_Count(&adv_stats.failures);
        return false;
    }

    adv_scan[0] = (uint8_t)(length + 1u);
    adv_scan[1] = GAP_ADTYPE_LOCAL_NAME_COMPLETE;
    (void)memcpy(&adv_scan[2], adv_name, length);
    (void)memcpy(&adv_scan[2u + length], tail, sizeof(tail));
    adv_scanLen = (uint8_t)(2u + length + sizeof(tail));
    status = GapAdv_loadByHandle(adv_handle, GAP_ADV_DATA_TYPE_SCAN_RSP, adv_scanLen, adv_scan);

    if (status == SUCCESS)
    {
        Adv_Count(&adv_stats.published);
        return true;
    }

    adv_stats.lastStatus = (uint8_t)status;
    Adv_Count(&adv_stats.failures);
    (void)ADV_ABORT_LOAD();

    if (prepared == SUCCESS)
    {
        if (GapAdv_enable(adv_handle, GAP_ADV_ENABLE_OPTIONS_USE_MAX, 0u) == SUCCESS)
        {
            Adv_Count(&adv_stats.reenables);
        }
    }

    return false;
}

/* Interval change: TI requires the set disabled for GapAdv_setParam. */
static void Adv_ApplyInterval(void)
{
    uint32_t interval = (adv_slowWanted == true) ? BMS_ADV_INTERVAL_SLOW : BMS_ADV_INTERVAL_FAST;
    bStatus_t status;
    bool applied;

    status = GapAdv_disable(adv_handle);
    applied = (status == SUCCESS) || (status == bleAlreadyInRequestedMode);

    if (applied == true)
    {
        status = GapAdv_setParam(adv_handle, GAP_ADV_PARAM_PRIMARY_INTERVAL_MIN, &interval);
        applied = (status == SUCCESS);
    }

    if (applied == true)
    {
        status = GapAdv_setParam(adv_handle, GAP_ADV_PARAM_PRIMARY_INTERVAL_MAX, &interval);
        applied = (status == SUCCESS);
    }

    if (applied == false)
    {
        adv_stats.lastStatus = (uint8_t)status;
        Adv_Count(&adv_stats.failures);
    }
    else
    {
        adv_slowApplied = adv_slowWanted;
        adv_stats.slow = (adv_slowApplied == true) ? 1u : 0u;
    }

    /* Advertising on again whatever happened (only called with no central). */
    (void)GapAdv_enable(adv_handle, GAP_ADV_ENABLE_OPTIONS_USE_MAX, 0u);
}

void BmsAdv_SetSlow(bool slow)
{
    adv_slowWanted = slow;
}

void BmsAdv_SetName(const char *name)
{
    size_t length;

    if (name == NULL)
    {
        return;
    }

    length = strlen(name);

    if ((length == 0u) || (length > BMS_ADV_NAME_MAX))
    {
        return;
    }

    (void)memset(adv_name, 0, sizeof(adv_name));
    (void)memcpy(adv_name, name, length);
    adv_nameDirty = true;
}

void BmsAdv_Attach(uint8_t advHandle)
{
    adv_handle = advHandle;
    adv_attached = true;
    adv_stats.attached = 1u;
}

void BmsAdv_Service(const BmsAfe_Reading *r, uint8_t periphFaults, bool connected, uint32_t nowMs)
{
    if ((adv_attached == false) || (connected == true))
    {
        return;
    }

    /* Interval first, in its own pass (one GAP operation per pass). */
    if (adv_slowWanted != adv_slowApplied)
    {
        Adv_ApplyInterval();
        return;
    }

    if ((adv_tried == true) &&
        ((uint32_t)(nowMs - adv_lastMs) < ((adv_slowApplied == true) ? BMS_ADV_SLOW_PERIOD_MS : BMS_ADV_MIN_PERIOD_MS)))
    {
        return;
    }

    /* A new name first, in its own pass: one prepare/load at a time. */
    if (adv_nameDirty == true)
    {
        adv_lastMs = nowMs;
        adv_tried = true;
        adv_nameDirty = (Adv_PublishName() == false);
        return;
    }

    BmsAdv_Encode(adv_stage, r, periphFaults);

    if ((adv_loadedOnce == true) && (adv_dirty == false) &&
        (memcmp(adv_stage, &adv_live[ADV_PAYLOAD_AT], BMS_ADV_PAYLOAD_LEN) == 0))
    {
        return; /* unchanged: no prepare, no advertising gap */
    }

    adv_lastMs = nowMs;
    adv_tried = true;
    Adv_Publish();
}

void BmsAdv_GetStats(BmsAdv_Stats *out)
{
    if (out != NULL)
    {
        *out = adv_stats;
    }
}
