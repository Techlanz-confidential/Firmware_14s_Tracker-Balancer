/**
 * @file  bms_advertise.c
 * @brief Pack summary in the advertising data (see bms_advertise.h).
 *
 *   BmsAdv_Service() (BLE task, while no phone is connected)
 *        |
 *   Sleep or awake changed? --> Adv_ApplyInterval(): 100 ms awake, 5 s in Sleep
 *        |
 *   name changed? ------------> Adv_PublishName(): scan response
 *        |
 *   due (rate limit)? --------> BmsAdv_Encode(): reading -> 20 byte payload
 *                                    |
 *                               GapAdv_prepareLoadByHandle() -> GapAdv_loadByHandle()
 *                                    |
 *                               refused again and again: BmsAdv_Healthy() is false -> controlled reset
 */
#include "bms_advertise.h"

#include <string.h> /* memcpy, memset, memcmp, strlen */

#include "ti/ble/stack_util/icall/app/icall_ble_api.h" /* GapAdv_* through ICall */
#include "2_AFE_Layer/bms_core.h"                      /* BmsCore_ButtonFlag             */
#include "1_Init/bms_version.h"                        /* BMS_BUILD_MODE, BMS_PRODUCT_ID */

/*============================================================================*/
/*                                 LAYOUT                                     */
/*============================================================================*/

/* Advertising data budget (legacy advertising: 31 bytes at most):
 *   flags AD          3 bytes  [len 0x02, type 0x01, value]
 *   16-bit UUID AD    4 bytes  [len 0x03, type 0x02, 0xF0, 0xFF]
 *   manufacturer AD  24 bytes  [len 0x17, type 0xFF, company lo, hi, 20-byte payload]
 *   total            31 bytes (full legacy budget). */
#define ADV_HEADER_LEN   (7u)                       /* flags 3 + UUID 4, as SysConfig advData1 */
#define ADV_MANUF_LEN    (4u + BMS_ADV_PAYLOAD_LEN) /* length, type, company (2) + payload   */
#define ADV_PAYLOAD_AT   (ADV_HEADER_LEN + 4u)      /* payload offset in adv_live: 11        */
#define ADV_SERVICE_UUID (0xFFF0u)                  /* the BMS GATT service                  */

/* Payload byte 1: bits 3..0 chart state, bits 7..4 flags. */
#define ADV_STATE_MASK    (0x0Fu)   /* chart state field                          */
#define ADV_STATE_UNKNOWN (0x0Fu)   /* 15: no reading yet, or a state above 14    */
#define ADV_FLAG_FAULT    (1u << 4) /* a BMS fault is active                      */
#define ADV_FLAG_REG2_ON  (1u << 5) /* REG2 commanded on                          */
#define ADV_FLAG_AFE_DOWN (1u << 6) /* engine not measuring (not in RUN)          */
#define ADV_FLAG_MEASURED (1u << 7) /* measurement fields are real                */
#define ADV_SOC_UNKNOWN   (0xFFu)   /* byte 2 before the estimator is ready       */
#define ADV_TEMP_UNKNOWN  (0x80u)   /* bytes 7/8: -128 = no temperature           */
#define ADV_CURRENT_NONE  (0x8000u) /* bytes 5..6: no current sensing on this board */

/* SDK 9.23 icall_ble_api.h defines GapAdv_abortLoad(...) with ", ##__VA_ARGS__",
 * which this project's strict C99 cannot expand without arguments. Same ICall
 * call, in the form that header uses for its other no-argument functions. */
#if defined(IDX_GapAdv_abortLoad)
#define ADV_ABORT_LOAD() (icall_directAPI((uint32_t)IDX_GapAdv_abortLoad))
#else
#define ADV_ABORT_LOAD() GapAdv_abortLoad()
#endif

#define ADV_BUTTON_FLAG (0x80u) /* byte 16: SW1 pressed (wkButtonFlag)        */

_Static_assert(ADV_HEADER_LEN + ADV_MANUF_LEN == BMS_ADV_DATA_LEN, "advertising data length"); /* 7 + 24 = 31 */
_Static_assert(BMS_BUILD_MODE <= 0xFFu, "build variant is one byte");
_Static_assert((BMS_PRODUCT_ID >= BMS_PRODUCT_IBIS) && (BMS_PRODUCT_ID <= BMS_PRODUCT_MERLIN),
               "product ID must be IBIS (1), Falcon (2), or Merlin (3)");
_Static_assert(BMS_ADV_DATA_LEN <= 31u, "legacy advertising data is 31 bytes at most");

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

/* The set's data after the first load. Edited only between prepare and load. */
static uint8_t adv_live[BMS_ADV_DATA_LEN] = {
    0x02u,                                                                      /* [0]  flags AD length: type + 1 */
    GAP_ADTYPE_FLAGS,                                                           /* [1]  0x01                      */
    (uint8_t)(GAP_ADTYPE_FLAGS_BREDR_NOT_SUPPORTED | GAP_ADTYPE_FLAGS_GENERAL), /* [2]  0x06 LE only, general   */
    0x03u,                                                                      /* [3]  UUID AD length: type + 2  */
    GAP_ADTYPE_16BIT_MORE,                                                      /* [4]  0x02 incomplete 16-bit    */
    (uint8_t)(ADV_SERVICE_UUID & 0xFFu),                                        /* [5]  0xF0                      */
    (uint8_t)(ADV_SERVICE_UUID >> 8),                                           /* [6]  0xFF                      */
    (uint8_t)(ADV_MANUF_LEN - 1u),                                              /* [7]  23: type + company + 20   */
    GAP_ADTYPE_MANUFACTURER_SPECIFIC,                                           /* [8]  0xFF                      */
    (uint8_t)(BMS_ADV_COMPANY_ID & 0xFFu),                                      /* [9]  company id low            */
    (uint8_t)(BMS_ADV_COMPANY_ID >> 8),                                         /* [10] company id high           */
    /* [11..30] the 20-byte payload, written by Adv_Publish */
};
static uint8_t adv_stage[BMS_ADV_PAYLOAD_LEN]; /* next payload, compared with adv_live before publishing */

/* Scan response: name AD, TX power 0 dBm AD, connection interval 40..64 (x1.25 ms = 50..80 ms),
 * matching SysConfig's scanResData1. Edited only between prepare and load. */
#define ADV_SCAN_TAIL_LEN (9u)
#define ADV_SCAN_MAX      (2u + BMS_ADV_NAME_MAX + ADV_SCAN_TAIL_LEN)
_Static_assert(ADV_SCAN_MAX <= 31u, "legacy scan response is 31 bytes at most");
static uint8_t adv_scan[ADV_SCAN_MAX];       /* 2 + 20 + 9 = 31 bytes at most          */
static uint8_t adv_scanLen;                  /* bytes used in adv_scan                 */
static char adv_name[BMS_ADV_NAME_MAX + 1u]; /* staged name, 20 chars + terminator     */
static bool adv_nameDirty;                   /* the name must be (re)published         */
static bool adv_slowWanted;                  /* low power asks for the slow interval   */
static bool adv_slowApplied;                 /* the interval actually set              */
static uint8_t adv_handle;                   /* advertising set from SysConfig         */
static bool adv_attached;                    /* handle known (BmsAdv_Attach called)    */
static bool adv_loadedOnce;                  /* our buffer is the set's data */
static bool adv_button;                      /* wkButtonFlag as last encoded           */
static bool adv_tried;                       /* rate limit covers failed attempts too */
static bool adv_dirty;                       /* adv_live edited but the load was not accepted */
static uint32_t adv_lastMs;                  /* ms of the last publish attempt         */
static uint8_t adv_consecFails;              /* consecutive advertising stack failures  */
static uint8_t adv_disableWaitCount;         /* async GapAdv_disable passes awaited     */
static BmsAdv_Stats adv_stats;               /* counters for command 0x17 / frame 0xAD */

/*============================================================================*/
/*                                 ENCODER                                    */
/*============================================================================*/

/**
 * @brief Write a 16-bit unsigned integer into @p out in little-endian wire order.
 */
static void Adv_Put16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

/**
 * @brief Convert signed 0.1 degC reading to rounded int8 degC (clamped [-127..+127]).
 */
static uint8_t Adv_Degrees(int16_t dc)
{
    int32_t whole = (dc >= 0) ? (((int32_t)dc + 5) / 10) : (((int32_t)dc - 5) / 10);

    whole = (whole > 127) ? 127 : ((whole < -127) ? -127 : whole);

    return (uint8_t)(int8_t)whole;
}

/**
 * @brief Encode latest AFE reading snapshot and peripheral faults into 20-byte Format 5 beacon payload.
 *
 * @param[out] out           20-byte destination slice inside adv_live (manufacturer payload).
 * @param[in]  r             Latest BmsAfe_Reading snapshot (or NULL if AFE not ready yet).
 * @param[in]  periphFaults  Combined peripheral + AFE transport fault byte.
 * @param[in]  capacityMah   Configured pack capacity in mAh (encoded as capacityMah / 10 in bytes 18..19).
 */
void BmsAdv_Encode(uint8_t out[BMS_ADV_PAYLOAD_LEN], const BmsAfe_Reading *r, uint8_t periphFaults,
                   uint16_t capacityMah)
{
    uint8_t channel;           /* AFE channel / NTC pin index       */
    uint8_t flags = 0u;        /* byte 1 bits 7..4                  */
    uint16_t minMv = 0xFFFFu;  /* lowest used cell (0xFFFF = none)  */
    uint16_t maxMv = 0u;       /* highest used cell                 */
    int16_t minDc = INT16_MAX; /* coldest measured NTC, 0.1 degC    */
    int16_t maxDc = INT16_MIN; /* hottest measured NTC, 0.1 degC    */

    /* 20-byte payload (bms_advertise.h), little endian. Defaults first: */
    (void)memset(out, 0, BMS_ADV_PAYLOAD_LEN);
    out[0] = BMS_ADV_FORMAT_VERSION;                    /* [0] format 5                          */
    out[2] = ADV_SOC_UNKNOWN;                           /* [2] SOC unknown until ready           */
    Adv_Put16(&out[5], 0u);                             /* [5..6] voltage mode: always 0 A       */
    out[7] = ADV_TEMP_UNKNOWN;                          /* [7] coldest NTC unknown               */
    out[8] = ADV_TEMP_UNKNOWN;                          /* [8] hottest NTC unknown               */
    out[15] = periphFaults;                             /* [15] peripheral fault byte (0xAA[15]) */
    out[16] = (uint8_t)BMS_BUILD_MODE;                  /* [16] 1 voltage, 2 current             */
    out[17] = (uint8_t)BMS_PRODUCT_ID;                  /* [17] 1 IBIS, 2 Falcon, 3 Merlin       */
    Adv_Put16(&out[18], (uint16_t)(capacityMah / 10u)); /* [18..19] capacity in mAh / 10   */
    adv_button = BmsCore_ButtonFlag();

    if (r == NULL) /* no reading yet: state unknown, AFE not measuring */
    {
        out[1] = (uint8_t)(ADV_STATE_UNKNOWN | ADV_FLAG_AFE_DOWN);
        out[16] |= (adv_button == true) ? ADV_BUTTON_FLAG : 0u;

        return;
    }

    flags = ADV_FLAG_MEASURED;                                                        /* bit 7 */
    flags |= ((r->activeAfeFaults & BMS_FAULT_MASK_BMS) != 0u) ? ADV_FLAG_FAULT : 0u; /* bit 4 */
    flags |= (r->reg2Live == (uint8_t)BMS_AFE_REG2_LIVE_ON) ? ADV_FLAG_REG2_ON : 0u;  /* bit 5 */
    flags |= (r->state != (uint8_t)BMS_AFE_ST_RUN) ? ADV_FLAG_AFE_DOWN : 0u;          /* bit 6 */
    /* [1] chart state (0..14, else 15) in bits 3..0, flags in bits 7..4 */
    out[1] = (uint8_t)((r->storageActive                              ? 12u
                        : (r->model.batteryState < ADV_STATE_UNKNOWN) ? r->model.batteryState
                                                                      : ADV_STATE_UNKNOWN) |
                       flags);
    /* [2] SOC 0..100 once the estimator has 20 valid readings */
    out[2] = ((r->model.ready != 0u) && (r->model.socPercent <= 100u)) ? r->model.socPercent : ADV_SOC_UNKNOWN;
    /* [3..4] pack (stack) voltage in 10 mV: 16 bits reach 655 V */
    Adv_Put16(&out[3], (uint16_t)(((r->packMv / 10u) > 0xFFFFu) ? 0xFFFFu : (r->packMv / 10u)));

    if (BMS_CURRENT_SENSING)
    {
        Adv_Put16(&out[5], ADV_CURRENT_NONE); /* until the first current reading */
    }
    out[16] |= (adv_button == true) ? ADV_BUTTON_FLAG : 0u;
    /* [5..6] pack current (CC3) in signed 10 mA units once read (leave 0x8000 if not yet or unscaled). */
    if (BMS_CURRENT_SENSING && (r->currentsCycle != 0u) && (r->currentUnit >= 1u) && (r->currentUnit <= 4u))
    {
        static const int32_t scale10mA_mul[4] = {1, 1, 1, 10};
        static const int32_t scale10mA_div[4] = {100, 10, 1, 1};
        int32_t i10mA =
            ((int32_t)r->cc3Current * scale10mA_mul[r->currentUnit - 1u]) / scale10mA_div[r->currentUnit - 1u];

        if (i10mA > INT16_MAX)
        {
            i10mA = INT16_MAX;
        }
        else if (i10mA < (INT16_MIN + 1)) /* preserve 0x8000 as ADV_CURRENT_NONE sentinel */
        {
            i10mA = INT16_MIN + 1;
        }
        Adv_Put16(&out[5], (uint16_t)(int16_t)i10mA);
    }

    if (r->ntcMeasured == true) /* NTC values valid */
    {
        /* All six pins (telemetry 0xAA mask 0x3F); an open or shorted one is not a temperature. */
        for (channel = 0u; channel < (uint8_t)(sizeof(r->ntcDc) / sizeof(r->ntcDc[0])); channel++)
        {
            if ((r->ntcDc[channel] > BMS_AFE_NTC_OPEN_DC) && (r->ntcDc[channel] < BMS_AFE_NTC_SHORT_DC))
            {
                minDc = (r->ntcDc[channel] < minDc) ? r->ntcDc[channel] : minDc;
                maxDc = (r->ntcDc[channel] > maxDc) ? r->ntcDc[channel] : maxDc;
            }
        }

        if (minDc <= maxDc) /* at least one real temperature; else both stay unknown */
        {
            out[7] = Adv_Degrees(minDc); /* [7] whole degC, signed */
            out[8] = Adv_Degrees(maxDc); /* [8] */
        }
    }

    for (channel = 0u; channel < BMS_AFE_CHANNELS; channel++) /* lowest/highest of the used cells */
    {
        if ((r->cellMap & (1u << channel)) != 0u) /* used on this pack */
        {
            uint16_t mv = (r->channelMv[channel] > 0) ? (uint16_t)r->channelMv[channel] : 0u;
            minMv = (mv < minMv) ? mv : minMv;
            maxMv = (mv > maxMv) ? mv : maxMv;
        }
    }

    Adv_Put16(&out[9], (minMv == 0xFFFFu) ? 0u : minMv); /* [9..10] lowest cell, mV (0 = none) */
    Adv_Put16(&out[11], maxMv);                          /* [11..12] highest cell, mV         */
    Adv_Put16(&out[13], (uint16_t)r->activeAfeFaults);   /* [13..14] fault map bits 0..15     */
}

/*============================================================================*/
/*                                PUBLISHER                                   */
/*============================================================================*/

/**
 * @brief Increment a 16-bit advertising diagnostic counter without wrapping.
 */
static void Adv_Count(uint16_t *counter)
{
    if (*counter < 0xFFFFu)
    {
        (*counter)++;
    }
}

/**
 * @brief Record one GAP advertising failure code and increment saturating diagnostics.
 *
 * @param[in] status  Non-SUCCESS BLE stack status code returned by GapAdv_*.
 */
static void Adv_RecordFailure(bStatus_t status)
{
    /* Latch last stack error code and advance saturating counters for 0xAD health diagnostics. */
    adv_stats.lastStatus = (uint8_t)status;
    Adv_Count(&adv_stats.failures);
    if (adv_consecFails < UINT8_MAX)
    {
        adv_consecFails++;
    }
}

/**
 * @brief Prepare advertising buffer edit session and report whether stack accepted prepareLoad.
 *
 * @param[out] prepared  Raw GapAdv_prepareLoadByHandle status needed to decide post-abort re-enable.
 *
 * @return true if advertising buffer is safe to edit and pass to Adv_LoadAndFinish().
 */
static bool Adv_Prepare(bStatus_t *prepared)
{
    /* SUCCESS: advertising was on and is now off until the load.
     * bleAlreadyInRequestedMode: it was off; the load leaves it off. */
    *prepared = GapAdv_prepareLoadByHandle(adv_handle, GAP_ADV_FREE_OPTION_DONT_FREE);

    if ((*prepared != SUCCESS) && (*prepared != bleAlreadyInRequestedMode)) /* refused: nothing opened */
    {
        Adv_RecordFailure(*prepared);
        return false;
    }

    return true;
}

/**
 * @brief Commit edited advertising/scan-response buffer and clean up on load refusal.
 *
 * @param[in] prepared  Status returned by Adv_Prepare().
 * @param[in] dataType  GAP_ADV_DATA_TYPE_ADV or GAP_ADV_DATA_TYPE_SCAN_RSP.
 * @param[in] len       Payload length in bytes (<= 31).
 * @param[in] buf       Live static buffer handed to the BLE stack.
 *
 * @return true if stack accepted the updated payload; false after abort and conditional re-enable.
 */
static bool Adv_LoadAndFinish(bStatus_t prepared, uint8_t dataType, uint8_t len, uint8_t *buf)
{
    bStatus_t status = GapAdv_loadByHandle(adv_handle, dataType, len, buf);

    if (status == SUCCESS) /* accepted; advertising re-enabled by the stack if prepare stopped it */
    {
        adv_consecFails = 0u;
        Adv_Count(&adv_stats.published);
        return true;
    }

    /* Never leave a prepare open: restore advertising if prepare had stopped it. */
    Adv_RecordFailure(status);
    (void)ADV_ABORT_LOAD();

    if (prepared == SUCCESS) /* prepare had stopped advertising: start it again */
    {
        if (GapAdv_enable(adv_handle, GAP_ADV_ENABLE_OPTIONS_USE_MAX, 0u) == SUCCESS)
        {
            Adv_Count(&adv_stats.reenables);
        }
    }

    return false;
}

/**
 * @brief Publish updated manufacturer payload safely using TI GAP prepareLoad/loadByHandle protocol.
 */
static void Adv_Publish(void)
{
    bStatus_t prepared;

    if (Adv_Prepare(&prepared) == false)
    {
        return;
    }

    /* The stack no longer reads the buffer: edit, then hand it back (31 bytes). */
    (void)memcpy(&adv_live[ADV_PAYLOAD_AT], adv_stage, BMS_ADV_PAYLOAD_LEN);

    if (Adv_LoadAndFinish(prepared, GAP_ADV_DATA_TYPE_ADV, BMS_ADV_DATA_LEN, adv_live) == true)
    {
        adv_loadedOnce = true; /* our buffer is now the set's data */
        adv_dirty = false;
    }
    else
    {
        adv_dirty = true; /* the radio may still send the old bytes: publish again */
    }
}

/**
 * @brief Build and publish complete scan response (0x09 local name, TX power, 50..80 ms conn interval).
 *
 * @return true if stack accepted new scan response; false if refused (retried next service pass).
 */
static bool Adv_PublishName(void)
{
    /* After the name, exactly as SysConfig's scanResData1 (9 bytes):
     * TX power AD [0x02, 0x0A, 0 dBm], connection interval AD
     * [0x05, 0x12, min 40 lo/hi, max 64 lo/hi] (x 1.25 ms = 50..80 ms). */
    static const uint8_t tail[ADV_SCAN_TAIL_LEN] = {
        0x02u, GAP_ADTYPE_POWER_LEVEL, 0x00u, 0x05u, GAP_ADTYPE_PERIPHERAL_CONN_INTERVAL_RANGE, 40u, 0u, 64u, 0u,
    };
    bStatus_t prepared;                         /* prepare result (was advertising on?) */
    uint8_t length = (uint8_t)strlen(adv_name); /* 1..20 (checked in BmsAdv_SetName)    */

    if (Adv_Prepare(&prepared) == false)
    {
        return false;
    }

    adv_scan[0] = (uint8_t)(length + 1u);                     /* name AD length: type + name      */
    adv_scan[1] = GAP_ADTYPE_LOCAL_NAME_COMPLETE;             /* 0x09                             */
    (void)memcpy(&adv_scan[2], adv_name, length);             /* the name, no terminator          */
    (void)memcpy(&adv_scan[2u + length], tail, sizeof(tail)); /* TX power + interval, 9 bytes     */
    adv_scanLen = (uint8_t)(2u + length + sizeof(tail));      /* 12..31 bytes                     */

    return Adv_LoadAndFinish(prepared, GAP_ADV_DATA_TYPE_SCAN_RSP, adv_scanLen, adv_scan);
}

/* Interval change: TI requires the set disabled for GapAdv_setParam. */
/**
 * @brief Reprogram primary advertising interval (100 ms fast awake vs 5 s slow low-power).
 *
 * @param[in] forceEnable  True during periodic service (re-enables even if already off);
 *                         false during pre-start disconnect refresh so the caller enables once.
 */
static void Adv_ApplyInterval(bool forceEnable)
{
    /* x 0.625 ms: 160 = 100 ms, 8000 = 5 s. TI's parameter is a uint32_t. */
    uint32_t interval = (adv_slowWanted == true) ? BMS_ADV_INTERVAL_SLOW : BMS_ADV_INTERVAL_FAST;
    bStatus_t status; /* last GAP status */
    bool wasEnabled;  /* advertising was active before disable */
    bool applied;     /* every step accepted so far */
    bool waitingDisable = false;

    status = GapAdv_disable(adv_handle);
    wasEnabled = (status == SUCCESS);
    applied = (wasEnabled == true) || (status == bleAlreadyInRequestedMode); /* already off is fine */

    if (applied == true) /* minimum interval */
    {
        status = GapAdv_setParam(adv_handle, GAP_ADV_PARAM_PRIMARY_INTERVAL_MIN, &interval);
        applied = (status == SUCCESS);
    }

    if (applied == true) /* maximum interval, the same: a fixed interval */
    {
        status = GapAdv_setParam(adv_handle, GAP_ADV_PARAM_PRIMARY_INTERVAL_MAX, &interval);
        applied = (status == SUCCESS);
    }

    if (applied == false)
    {
        if ((status == bleNotReady) && (adv_disableWaitCount < 10u))
        {
            /* GapAdv_disable completes asynchronously after the active RF event; keep
             * advertising disabled across this pass so the next pass sees it idle cleanly. */
            adv_disableWaitCount++;
            waitingDisable = true;
        }
        else
        {
            adv_disableWaitCount = 0u;
            Adv_RecordFailure(status);
        }
    }
    else /* both set */
    {
        adv_disableWaitCount = 0u;
        adv_slowApplied = adv_slowWanted;
        adv_stats.slow = (adv_slowApplied == true) ? 1u : 0u;
    }

    if ((waitingDisable == false) && ((wasEnabled == true) || (forceEnable == true)))
    {
        /* Advertising on again when previously active or during periodic service. */
        status = GapAdv_enable(adv_handle, GAP_ADV_ENABLE_OPTIONS_USE_MAX, 0u);
        if ((status != SUCCESS) && (status != bleAlreadyInRequestedMode))
        {
            Adv_RecordFailure(status);
        }
        else if (applied == true)
        {
            adv_consecFails = 0u;
        }
    }
    else if (applied == true)
    {
        adv_consecFails = 0u;
    }
}

/**
 * @brief Report whether advertising has stayed free of sustained consecutive stack failures.
 *
 * @param[out] lastStatus  Optional destination for last non-SUCCESS GAP status byte.
 *
 * @return true while healthy; false after 10 consecutive advertising failures.
 */
bool BmsAdv_Healthy(uint8_t *lastStatus)
{
    if (lastStatus != NULL)
    {
        *lastStatus = adv_stats.lastStatus;
    }

    return adv_consecFails < 10u;
}

/**
 * @brief Select slow low-power advertising (5 s) vs fast awake advertising (100 ms).
 */
void BmsAdv_SetSlow(bool slow)
{
    adv_slowWanted = slow;
}

/**
 * @brief Stage a validated pack name (1..20 chars) for the next scan-response update.
 */
void BmsAdv_SetName(const char *name)
{
    size_t length; /* characters, without the terminator */

    if (name == NULL)
    {
        return;
    }

    length = strlen(name);

    if ((length == 0u) || (length > BMS_ADV_NAME_MAX)) /* must fit the 31-byte scan response */
    {
        return; /* keep the last good name */
    }

    (void)memset(adv_name, 0, sizeof(adv_name)); /* terminator guaranteed */
    (void)memcpy(adv_name, name, length);
    adv_nameDirty = true;
}

/**
 * @brief Bind SysConfig advertising handle (from Peripheral_start) to the live beacon publisher.
 */
void BmsAdv_Attach(uint8_t advHandle)
{
    adv_handle = advHandle;
    adv_attached = true;
    adv_stats.attached = 1u;
}

/**
 * @brief Service BLE advertising rate limits, power-mode intervals, renamed scan-rsp, and live payload.
 *
 * @param[in] r             Latest AFE reading snapshot from BmsCore_GetReading() (NULL if none yet).
 * @param[in] periphFaults  Board peripheral fault bitmask.
 * @param[in] capacityMah   Configured pack capacity in mAh for Format 5 bytes [18..19].
 * @param[in] connected     True while a central is connected (advertising updates skipped).
 * @param[in] nowMs         Current millisecond uptime for 2 s / 5 s publish rate limiting.
 */
void BmsAdv_Service(const BmsAfe_Reading *r, uint8_t periphFaults, uint16_t capacityMah, bool connected, uint32_t nowMs)
{
    if ((adv_attached == false) || (connected == true)) /* no set yet, or a central: nothing to advertise */
    {
        return;
    }

    /* Interval first, in its own pass (one GAP operation per pass). */
    if (adv_slowWanted != adv_slowApplied)
    {
        Adv_ApplyInterval(true);

        return;
    }

    /* Rate limit, failed attempts included: 2 s awake, 5 s in low power. A press goes out at once. */
    if ((adv_tried == true) && ((adv_button == true) || (BmsCore_ButtonFlag() == false)) &&
        ((uint32_t)(nowMs - adv_lastMs) < ((adv_slowApplied == true) ? BMS_ADV_SLOW_PERIOD_MS : BMS_ADV_MIN_PERIOD_MS)))
    {
        return;
    }

    /* A new name first, in its own pass: one prepare/load at a time. */
    if (adv_nameDirty == true)
    {
        adv_nameDirty = (Adv_PublishName() == false); /* stays dirty until accepted */
        /* Do not lock out the very first Format 5 payload publish at boot for 2 s behind name load. */
        if (adv_loadedOnce == true)
        {
            adv_lastMs = nowMs;
            adv_tried = true;
        }

        return;
    }

    BmsAdv_Encode(adv_stage, r, periphFaults, capacityMah); /* the payload as it should be */

    /* Same as what is in the air (and the last load was accepted): nothing to do. */
    if ((adv_loadedOnce == true) && (adv_dirty == false) &&
        (memcmp(adv_stage, &adv_live[ADV_PAYLOAD_AT], BMS_ADV_PAYLOAD_LEN) == 0))
    {
        return; /* unchanged: no prepare, no advertising gap */
    }

    adv_lastMs = nowMs;
    adv_tried = true;
    Adv_Publish();
}

/**
 * @brief Immediately load fast interval, dirty scan-rsp name, and live Format 5 payload on disconnect.
 */
void BmsAdv_RefreshNow(const BmsAfe_Reading *r, uint8_t periphFaults, uint16_t capacityMah, uint32_t nowMs)
{
    if (adv_attached == false)
    {
        return;
    }

    adv_tried = false;

    if (adv_slowWanted != adv_slowApplied)
    {
        Adv_ApplyInterval(false);
    }

    if (adv_nameDirty == true)
    {
        adv_nameDirty = (Adv_PublishName() == false);
    }

    BmsAdv_Encode(adv_stage, r, periphFaults, capacityMah);
    if ((adv_loadedOnce == false) || (adv_dirty == true) ||
        (memcmp(adv_stage, &adv_live[ADV_PAYLOAD_AT], BMS_ADV_PAYLOAD_LEN) != 0))
    {
        adv_lastMs = nowMs;
        adv_tried = true;
        Adv_Publish();
    }
}

/**
 * @brief Copy accumulated advertising publish/refusal counters for frame 0xAD.
 */
void BmsAdv_GetStats(BmsAdv_Stats *out)
{
    if (out != NULL)
    {
        *out = adv_stats;
    }
}
