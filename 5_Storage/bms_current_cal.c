/**
 * @file  bms_current_cal.c
 * @brief Multi-point current calibration: fit, correction table and its NV record.
 * @see   bms_current_cal.h
 *
 *   0x23 1  BmsCurrentCal_SetPoint() x n   what the BMS and the meter read, at up to 10 currents
 *                  |
 *   0x23 2  BmsCurrentCal_Fit()            best shunt value, then a table of what is left over
 *                  |                       (a point far off the others is named and refused)
 *   0x1A 1  confirmed with the configuration -> BmsCurrentCal_Commit(): table to NV
 *                  |
 *   every current reading: BmsCurrentCal_Apply(raw) = the line between the two nearest points
 *
 *   Example: points (raw 10.00 A, real 10.70 A) and (raw 20.00 A, real 20.90 A).
 *            raw 15.00 A lies halfway: 10.70 + 0.5 x (20.90 - 10.70) = 15.80 A
 *
 *   The table belongs to one shunt value. With another one it is not used. Current build only.
 */
#include "bms_current_cal.h"

#include <stddef.h>
#include <string.h>

#include "bms_crc.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"
#include "ti/common/nv/nvintf.h"
#include <ti/common/nv/nvocmp.h>
#include <ti/drivers/dpl/HwiP.h>

#define CAL_ITEMID        (0x08u) /* NVINTF_SYSID_APP item; 1 is the old fault log, 7 the flight log */
#define CAL_VERSION       (1u)
#define CAL_MIN_10MA      (100)   /* a point under 1 A says little about the gain                    */
#define CAL_MAX_10MA      (32000) /* the AFE saturates at 327.67 A                                   */
#define CAL_GAP_10MA      (50)    /* points at least 0.5 A apart                                     */
#define CAL_OFF_10MA      (50)    /* a point may miss the fit by 0.5 A, or by 10 %                   */
#define CAL_SHUNT_MIN_X10 (100)   /* as configuration field 18                                       */
#define CAL_SHUNT_MAX_X10 (10000)

/* NV record, 46 bytes. Points sorted, unused ones 0. */
typedef struct
{
    uint16_t version;
    uint8_t  count;
    uint8_t  pad;
    uint16_t shuntX10;
    int16_t  raw[BMS_CURRENT_CAL_POINTS];   /* AFE reading with this shunt's gain */
    int16_t  meter[BMS_CURRENT_CAL_POINTS]; /* the real current                   */
    uint16_t crc;
} Cal_Record;

_Static_assert((sizeof(Cal_Record) == 48u) && (offsetof(Cal_Record, crc) == 46u), "calibration record layout");

static Cal_Record          cal_live;   /* in use when its shunt is the AFE's */
static Cal_Record          cal_staged;
static BmsCurrentCal_State cal_state;
static uint8_t             cal_entered;
static int16_t             cal_bms[BMS_CURRENT_CAL_POINTS]; /* as entered */
static int16_t             cal_meter[BMS_CURRENT_CAL_POINTS];

static int32_t Cal_Abs(int32_t value)
{
    return (value < 0) ? -value : value;
}

/** @brief Division rounded to the nearest, for a positive divisor. */
static int32_t Cal_Divide(int64_t value, int64_t by)
{
    return (int32_t)((value + ((value < 0) ? -(by / 2) : (by / 2))) / by);
}

static int16_t Cal_Limit(int32_t value)
{
    return (int16_t)((value > INT16_MAX) ? INT16_MAX : ((value < -INT16_MAX) ? -INT16_MAX : value));
}

/**
 * @brief Piecewise linear map from[] -> to[] through (0, 0); beyond the ends the last difference stays.
 */
static int16_t Cal_Map(const int16_t *from, const int16_t *to, uint8_t count, int32_t value)
{
    int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; /* the points on the zero side and on the far side */
    bool    found = false;
    uint8_t i;

    for (i = 0u; i < count; i++)
    {
        /* Walk outwards from zero on the side of the value. */
        uint8_t n = (value > 0) ? i : (uint8_t)(count - 1u - i);

        if ((value == 0) || ((from[n] > 0) != (value > 0)))
        {
            continue;
        }
        x1 = from[n];
        y1 = to[n];
        if (Cal_Abs(value) <= Cal_Abs(x1))
        {
            found = true;
            break;
        }
        x0 = x1;
        y0 = y1;
    }

    if (found == false)
    {
        return Cal_Limit(value + (y0 - x0));
    }

    /* Both factors are under 2^15 in size: the same sign on both sides of the pair. */
    return Cal_Limit(y0 + Cal_Divide((int64_t)(value - x0) * (y1 - y0) * ((x1 > x0) ? 1 : -1), Cal_Abs(x1 - x0)));
}

static bool Cal_RecordOk(const Cal_Record *record)
{
    return (record->version == CAL_VERSION) && (record->count <= BMS_CURRENT_CAL_POINTS) &&
           (record->crc == BmsCrc16(record, offsetof(Cal_Record, crc)));
}

static NVINTF_itemID_t Cal_Item(NVINTF_nvFuncts_t *nv)
{
    NVINTF_itemID_t id = {.systemID = NVINTF_SYSID_APP, .itemID = CAL_ITEMID, .subID = 0u};

    (void)memset(nv, 0, sizeof(*nv));
    NVOCMP_loadApiPtrsMin(nv);

    return id;
}

static void Cal_Use(const Cal_Record *record)
{
    uintptr_t key = HwiP_disable(); /* the SWI never sees half a table */

    cal_live = *record;
    HwiP_restore(key);
}

void BmsCurrentCal_Load(void)
{
    NVINTF_nvFuncts_t nv;
    NVINTF_itemID_t   id = Cal_Item(&nv);
    Cal_Record        record;

    if ((nv.readItem == NULL) || (nv.readItem(id, 0u, (uint16_t)sizeof(record), &record) != SUCCESS) ||
        (Cal_RecordOk(&record) == false))
    {
        (void)memset(&record, 0, sizeof(record));
    }

    Cal_Use(&record);
    cal_state   = BMS_CURRENT_CAL_IDLE;
    cal_entered = 0u;
}

bool BmsCurrentCal_SetPoint(uint8_t index, int16_t bms10mA, int16_t meter10mA)
{
    if ((index >= BMS_CURRENT_CAL_POINTS) || ((index != 0u) && (index > cal_entered)) ||
        ((bms10mA > 0) != (meter10mA > 0)) || (Cal_Abs(bms10mA) < CAL_MIN_10MA) || (Cal_Abs(meter10mA) < CAL_MIN_10MA) ||
        (Cal_Abs(bms10mA) > CAL_MAX_10MA) || (Cal_Abs(meter10mA) > CAL_MAX_10MA))
    {
        return false;
    }

    cal_bms[index]   = bms10mA;
    cal_meter[index] = meter10mA;
    cal_entered      = (uint8_t)(index + 1u);

    return true;
}

bool BmsCurrentCal_Fit(uint8_t count, uint16_t liveShuntX10, uint16_t *newShuntX10, uint8_t *badPoint)
{
    Cal_Record next = {0};
    int64_t    cross = 0, square = 0;
    int32_t    shunt;
    uint8_t    i;

    *badPoint = 0xFFu;
    if ((count == 0u) || (count != cal_entered))
    {
        return false;
    }

    /* Least squares through zero: I_bms x R_live = V_shunt = I_meter x R_new. The BMS readings
     * may already hold a correction: undo it first. */
    for (i = 0u; i < count; i++)
    {
        int32_t raw = BmsCurrentCal_Raw(cal_bms[i], liveShuntX10);

        cross  += (int64_t)raw * cal_meter[i];
        square += (int64_t)cal_meter[i] * cal_meter[i];
    }
    if (((cross * 4) <= square) || (cross >= (square * 4))) /* the wrong unit, or no signal */
    {
        return false;
    }
    shunt = Cal_Divide(cross * liveShuntX10, square);
    if ((shunt < CAL_SHUNT_MIN_X10) || (shunt > CAL_SHUNT_MAX_X10))
    {
        return false;
    }

    next.version  = CAL_VERSION;
    next.shuntX10 = (uint16_t)shunt;

    for (i = 0u; i < count; i++)
    {
        int32_t raw   = Cal_Divide((int64_t)BmsCurrentCal_Raw(cal_bms[i], liveShuntX10) * liveShuntX10, shunt);
        int32_t meter = cal_meter[i];
        int32_t miss  = Cal_Abs(raw - meter);
        uint8_t at    = next.count;

        *badPoint = i;
        if ((miss > CAL_OFF_10MA) && ((miss * 10) > Cal_Abs(meter)))
        {
            return false; /* mistyped, or not taken at a steady current */
        }
        if ((Cal_Abs(raw) > INT16_MAX) || (Cal_Abs(raw) < CAL_OFF_10MA))
        {
            return false;
        }

        for (; (at > 0u) && (next.raw[at - 1u] > raw); at--) /* keep them sorted */
        {
            next.raw[at]   = next.raw[at - 1u];
            next.meter[at] = next.meter[at - 1u];
        }
        next.raw[at]   = (int16_t)raw;
        next.meter[at] = (int16_t)meter;
        next.count++;

        if (((at > 0u) && (((raw - next.raw[at - 1u]) < CAL_GAP_10MA) || ((meter - next.meter[at - 1u]) < CAL_GAP_10MA))) ||
            (((at + 1u) < next.count) &&
             (((next.raw[at + 1u] - raw) < CAL_GAP_10MA) || ((next.meter[at + 1u] - meter) < CAL_GAP_10MA))))
        {
            return false; /* the same current twice, or in the wrong order */
        }
    }

    next.crc     = BmsCrc16(&next, offsetof(Cal_Record, crc));
    cal_staged   = next;
    cal_state    = BMS_CURRENT_CAL_STAGED;
    *newShuntX10 = (uint16_t)shunt;
    *badPoint    = 0xFFu;

    return true;
}

void BmsCurrentCal_StageClear(uint16_t liveShuntX10)
{
    (void)memset(&cal_staged, 0, sizeof(cal_staged));
    cal_staged.version  = CAL_VERSION;
    cal_staged.shuntX10 = liveShuntX10;
    cal_staged.crc      = BmsCrc16(&cal_staged, offsetof(Cal_Record, crc));
    cal_state           = BMS_CURRENT_CAL_STAGED;
}

void BmsCurrentCal_Commit(uint16_t liveShuntX10)
{
    NVINTF_nvFuncts_t nv;
    NVINTF_itemID_t   id = Cal_Item(&nv);
    Cal_Record        check;

    if (cal_state != BMS_CURRENT_CAL_STAGED)
    {
        return;
    }
    if (cal_staged.shuntX10 != liveShuntX10) /* another shunt value was entered after the fit */
    {
        cal_state = BMS_CURRENT_CAL_IDLE;
        return;
    }

    /* The configuration is stored already. If this fails, the old table has another shunt, or stays. */
    if ((nv.writeItem == NULL) || (nv.readItem == NULL) ||
        (nv.writeItem(id, (uint16_t)sizeof(cal_staged), &cal_staged) != SUCCESS) ||
        (nv.readItem(id, 0u, (uint16_t)sizeof(check), &check) != SUCCESS) ||
        (memcmp(&check, &cal_staged, sizeof(check)) != 0))
    {
        cal_state = BMS_CURRENT_CAL_SAVE_FAILED;
        return;
    }

    Cal_Use(&cal_staged);
    cal_state = BMS_CURRENT_CAL_SAVED;
}

void BmsCurrentCal_Drop(void)
{
    if (cal_state == BMS_CURRENT_CAL_STAGED)
    {
        cal_state = BMS_CURRENT_CAL_IDLE;
    }
}

BmsCurrentCal_State BmsCurrentCal_GetState(void)
{
    return cal_state;
}

uint8_t BmsCurrentCal_Count(uint16_t shuntX10)
{
    return (cal_live.shuntX10 == shuntX10) ? cal_live.count : 0u;
}

bool BmsCurrentCal_GetPoint(uint8_t index, int16_t *raw10mA, int16_t *meter10mA)
{
    if (index >= cal_live.count)
    {
        return false;
    }

    *raw10mA   = cal_live.raw[index];
    *meter10mA = cal_live.meter[index];

    return true;
}

int16_t BmsCurrentCal_Apply(int16_t raw10mA, uint16_t shuntX10)
{
    return Cal_Map(cal_live.raw, cal_live.meter, BmsCurrentCal_Count(shuntX10), raw10mA);
}

int16_t BmsCurrentCal_Raw(int16_t corrected10mA, uint16_t shuntX10)
{
    return Cal_Map(cal_live.meter, cal_live.raw, BmsCurrentCal_Count(shuntX10), corrected10mA);
}
