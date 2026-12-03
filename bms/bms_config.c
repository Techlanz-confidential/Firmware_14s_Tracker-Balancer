/**
 * @file  bms_config.c
 * @brief Device configuration record (see bms_config.h). BLE task only.
 */
#include "bms_config.h"

#include <string.h>

#include "ti/common/nv/nvintf.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

#include "bms_crc.h"
#include "bms_nv_layout.h"

/*============================================================================*/
/*                                 LIMITS                                     */
/*============================================================================*/

/* Ranges from the old firmware (BSW/CONFIG/bms_config.c). */
#define CFG_CAPACITY_MIN_MAH     (500u)
#define CFG_CAPACITY_MAX_MAH     (60000u)
#define CFG_CHARGE_MAX_MA        (60000u)
#define CFG_DISCHARGE_MAX_MA     (160000u)
#define CFG_BAL_START_MIN_MV     (10u)
#define CFG_BAL_START_MAX_MV     (500u)
#define CFG_BAL_MARGIN_MAX_MV    (200u)
#define CFG_BAL_MIN_CELL_MIN_MV  (3000u)
#define CFG_BAL_MIN_CELL_MAX_MV  (4200u)
#define CFG_STORAGE_MIN_MV       (3400u)
#define CFG_STORAGE_MAX_MV       (4000u)
#define CFG_AUTO_STORAGE_MAX_MIN (525600u) /* one year */
#define CFG_LANDING_MAX_DV       (1000u)
#define CFG_CELL_OFFSET_MV       (10)
#define CFG_PACK_OFFSET_MV       (10)
#define CFG_SHUNT_MIN            (100u)
#define CFG_SHUNT_MAX            (10000u)
#define CFG_SHUNT_DEFAULT        (1246u)
#define CFG_NTC_R25_MIN          (1000u)
#define CFG_NTC_R25_MAX          (50000u)
#define CFG_NTC_OFFSET_C         (20)

/* NV: two alternating slots. */
#define CFG_SLOT_FIRST (BMS_NV_CONFIG_A)
#define CFG_SLOTS      (2u)

_Static_assert(sizeof(BmsConfig) == 152u, "config record is 152 bytes on the wire");
_Static_assert(offsetof(BmsConfig, cellOffsetMv) == 36u, "config layout");
_Static_assert(offsetof(BmsConfig, ntcOffsetC) == 82u, "config layout");
_Static_assert(offsetof(BmsConfig, chemistry) == 90u, "config layout");
_Static_assert(offsetof(BmsConfig, password) == 136u, "config layout");
_Static_assert((BMS_NV_CONFIG_B - BMS_NV_CONFIG_A + 1) == CFG_SLOTS, "config NV slots");

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

typedef enum
{
    CFG_U8,
    CFG_U16,
    CFG_U32,
    CFG_I8,
    CFG_I16,
    CFG_I32,
    CFG_STR
} Cfg_Kind;

#define CFG_ROFF (1u << 0) /* write disabled in this build */

typedef struct
{
    uint8_t offset;
    uint8_t kind;
    uint8_t count; /* elements (bytes for strings) */
    uint8_t flags;
    int32_t min;
    int32_t max;
} Cfg_FieldInfo;

typedef struct
{
    uint16_t version;
    uint16_t length;
    uint32_t sequence;
    BmsConfig values;
    uint16_t reserved;
    uint16_t crc;
} Cfg_Slot;

_Static_assert(sizeof(Cfg_Slot) == 164u && offsetof(Cfg_Slot, crc) == 162u, "config slot layout");

#define F(member, kind, count, flags, lo, hi)                                                                          \
    {(uint8_t)offsetof(BmsConfig, member), (uint8_t)(kind), (uint8_t)(count), (uint8_t)(flags), (lo), (hi)}

#if (BMS_CFG_SHUNT_CAL_ENABLE == 1)
#define CFG_SHUNT_FLAGS (0u)
#else
#define CFG_SHUNT_FLAGS (CFG_ROFF)
#endif

/* Order = BmsConfig_Field. */
static const Cfg_FieldInfo cfg_fields[BMS_CFG_FIELD_COUNT] = {
    F(chemistry, CFG_STR, BMS_CFG_CHEMISTRY_LEN, 0u, 0, 0),
    F(cellCount, CFG_U8, 1u, 0u, 1, 16),
    F(capacityMah, CFG_U16, 1u, 0u, CFG_CAPACITY_MIN_MAH, CFG_CAPACITY_MAX_MAH),
    F(maxChargeCurrentMa, CFG_U32, 1u, 0u, 1, CFG_CHARGE_MAX_MA),
    F(maxDischargeCurrentMa, CFG_U32, 1u, 0u, 1, CFG_DISCHARGE_MAX_MA),
    F(balStartMv, CFG_U16, 1u, 0u, CFG_BAL_START_MIN_MV, CFG_BAL_START_MAX_MV),
    F(balStopMv, CFG_U16, 1u, 0u, 0, CFG_BAL_START_MAX_MV),
    F(balMarginMv, CFG_U16, 1u, 0u, 0, CFG_BAL_MARGIN_MAX_MV),
    F(balMinCellMv, CFG_U16, 1u, 0u, CFG_BAL_MIN_CELL_MIN_MV, CFG_BAL_MIN_CELL_MAX_MV),
    F(storageMv, CFG_U16, 1u, 0u, CFG_STORAGE_MIN_MV, CFG_STORAGE_MAX_MV),
    F(autoStorageMinutes, CFG_U32, 1u, 0u, 0, CFG_AUTO_STORAGE_MAX_MIN),
    F(lvl1LandingDv, CFG_U16, 1u, 0u, 0, CFG_LANDING_MAX_DV),
    F(lvl2LandingDv, CFG_U16, 1u, 0u, 0, CFG_LANDING_MAX_DV),
    F(deviceName, CFG_STR, BMS_CFG_NAME_LEN, 0u, 0, 0),
    F(batteryId, CFG_STR, BMS_CFG_BATTERY_ID_LEN, 0u, 0, 0),
    F(password, CFG_STR, BMS_CFG_PASSWORD_LEN, CFG_ROFF, 0, 0),
    F(cellOffsetMv, CFG_I16, BMS_CFG_CELLS, 0u, -CFG_CELL_OFFSET_MV, CFG_CELL_OFFSET_MV),
    F(packOffsetMv, CFG_I16, 1u, 0u, -CFG_PACK_OFFSET_MV, CFG_PACK_OFFSET_MV),
    F(shuntUohmX10, CFG_U16, 1u, CFG_SHUNT_FLAGS, CFG_SHUNT_MIN, CFG_SHUNT_MAX),
    F(currentCalClampMa, CFG_I32, 1u, CFG_SHUNT_FLAGS, 1, INT32_MAX),
    F(currentCalAfeMa, CFG_I32, 1u, CFG_SHUNT_FLAGS, 1, INT32_MAX),
    F(ntcNominalR, CFG_U16, BMS_CFG_NTCS, 0u, CFG_NTC_R25_MIN, CFG_NTC_R25_MAX),
    F(ntcOffsetC, CFG_I8, BMS_CFG_NTCS, 0u, -CFG_NTC_OFFSET_C, CFG_NTC_OFFSET_C),
    F(ntcEnabledMask, CFG_U8, 1u, 0u, 0, (1 << BMS_CFG_NTCS) - 1),
    F(cellIrMilliOhm, CFG_U16, 1u, 0u, 0, 0xFFFF),
};

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsConfig cfg_live;
static BmsConfig cfg_staged;
static uint32_t cfg_sequence;
static uint8_t cfg_source;
static BmsConfig_State cfg_state;
static BmsConfig_Result cfg_result;
static uint32_t cfg_since; /* editing: last write; awaiting: submit time */
static bool cfg_released;  /* SW1 seen released since the submit */

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

static bool Cfg_Reached(uint32_t now, uint32_t since, uint32_t span)
{
    return ((uint32_t)(now - since) >= span);
}

static uint8_t Cfg_Size(uint8_t kind)
{
    switch (kind)
    {
        case CFG_U8:
        case CFG_I8:
        case CFG_STR:
            return 1u;
        case CFG_U16:
        case CFG_I16:
            return 2u;
        default:
            return 4u;
    }
}

static int64_t Cfg_Get(const BmsConfig *c, const Cfg_FieldInfo *f, uint8_t index)
{
    const uint8_t *at = (const uint8_t *)c + f->offset + (index * Cfg_Size(f->kind));
    uint32_t raw = 0u;
    uint8_t byte;

    for (byte = 0u; byte < Cfg_Size(f->kind); byte++)
    {
        raw |= (uint32_t)at[byte] << (8u * byte);
    }

    switch (f->kind)
    {
        case CFG_I8:
            return (int8_t)raw;
        case CFG_I16:
            return (int16_t)raw;
        case CFG_I32:
            return (int32_t)raw;
        default:
            return raw;
    }
}

/* An accepted write: start (or continue) the staged copy. */
static void Cfg_StartEdit(uint32_t nowMs)
{
    if (cfg_state == BMS_CFG_IDLE)
    {
        cfg_staged = cfg_live;
        cfg_state = BMS_CFG_EDITING;
    }

    cfg_since = nowMs;
}

/* Printable ASCII, terminated inside the field. */
static bool Cfg_TextOk(const char *text, uint8_t size)
{
    uint8_t i;

    for (i = 0u; i < size; i++)
    {
        if (text[i] == '\0')
        {
            return true;
        }

        if ((text[i] < 0x20) || (text[i] > 0x7E))
        {
            return false;
        }
    }

    return false;
}

/*============================================================================*/
/*                              DEFAULTS, CHECKS                              */
/*============================================================================*/

void BmsConfig_Defaults(BmsConfig *out)
{
    uint8_t i;

    (void)memset(out, 0, sizeof(*out));
    (void)strncpy(out->chemistry, "LiPo", BMS_CFG_CHEMISTRY_LEN - 1u);
    out->cellCount = (uint8_t)BMS_CFG_CELLS;
    out->capacityMah = 30000u;
    out->maxChargeCurrentMa = 35000u;
    out->maxDischargeCurrentMa = 110000u;
    out->balStartMv = 50u;
    out->balStopMv = 20u;
    out->balMarginMv = 8u;
    out->balMinCellMv = 3400u;
    out->storageMv = 3800u;
    out->autoStorageMinutes = 0u;
    /* 4.35 V and 3.35 V per cell, as the old defaults (14S: 60.9 V, 46.9 V). */
    out->lvl1LandingDv = (uint16_t)(((261u * BMS_CFG_CELLS) + 3u) / 6u);
    out->lvl2LandingDv = (uint16_t)(((201u * BMS_CFG_CELLS) + 3u) / 6u);
    (void)strncpy(out->deviceName, "VouwlBatt", BMS_CFG_NAME_LEN - 1u);
    (void)strncpy(out->batteryId, "VOUWL_Batt_01", BMS_CFG_BATTERY_ID_LEN - 1u);
    out->shuntUohmX10 = CFG_SHUNT_DEFAULT;
    out->currentCalClampMa = 1;
    out->currentCalAfeMa = 1;

    for (i = 0u; i < BMS_CFG_NTCS; i++)
    {
        out->ntcNominalR[i] = 10000u;
    }

    out->ntcEnabledMask = 0x3Du; /* TS2 not fitted (AFE pin disabled), as telemetry 0xAA */
}

bool BmsConfig_Valid(const BmsConfig *c, const BmsThresholds *t)
{
    uint8_t field;
    uint8_t index;
    const Cfg_FieldInfo *f;
    int64_t value;

    if (c == NULL)
    {
        return false;
    }

    for (field = 0u; field < (uint8_t)BMS_CFG_FIELD_COUNT; field++)
    {
        f = &cfg_fields[field];

        if (f->kind == (uint8_t)CFG_STR)
        {
            if (Cfg_TextOk((const char *)c + f->offset, f->count) == false)
            {
                return false;
            }

            continue;
        }

        for (index = 0u; index < f->count; index++)
        {
            value = Cfg_Get(c, f, index);

            if ((value < f->min) || (value > f->max))
            {
                return false;
            }
        }
    }

    /* Cross-field rules of the old firmware. */
    if ((strncmp(c->deviceName, BMS_CFG_NAME_PREFIX, sizeof(BMS_CFG_NAME_PREFIX) - 1u) != 0) ||
        (c->balStopMv >= c->balStartMv))
    {
        return false;
    }

    /* Gain between 0.25 and 4: a mistyped pair cannot turn 25 A into 800 A. */
    if ((((int64_t)c->currentCalClampMa * 4) < c->currentCalAfeMa) ||
        (((int64_t)c->currentCalAfeMa * 4) < c->currentCalClampMa))
    {
        return false;
    }

    /* Storage must sit above the undervoltage trip, or reaching it trips CUV. */
    if ((t != NULL) && (c->storageMv <= t->cuvTripMv))
    {
        return false;
    }

    for (index = 0u; index < sizeof(c->reserved); index++)
    {
        if (c->reserved[index] != 0u)
        {
            return false;
        }
    }

    return true;
}

/*============================================================================*/
/*                                   NV                                       */
/*============================================================================*/

static uint16_t Cfg_SlotCrc(const Cfg_Slot *slot)
{
    return BmsCrc16(slot, offsetof(Cfg_Slot, crc));
}

/* One NV buffer for selecting, loading and saving (kept off the 1 KB BLE stack). */
static Cfg_Slot cfg_scratch;

typedef struct
{
    uint32_t sequence; /* of the newest valid slot */
    uint8_t newest;    /* its index */
    uint8_t next;      /* slot to write: never the newest valid one */
    bool found;
    bool readError;
} Cfg_Selection;

static bool Cfg_SlotOk(void)
{
    return (cfg_scratch.version == BMS_CFG_VERSION) && (cfg_scratch.length == sizeof(BmsConfig)) &&
           (cfg_scratch.crc == Cfg_SlotCrc(&cfg_scratch)) && (BmsConfig_Valid(&cfg_scratch.values, NULL) == true);
}

static void Cfg_Select(Cfg_Selection *sel)
{
    uint8_t i;
    int rc;

    (void)memset(sel, 0, sizeof(*sel));

    for (i = 0u; i < CFG_SLOTS; i++)
    {
        rc = (int)osal_snv_read((osalSnvId_t)(CFG_SLOT_FIRST + i), (osalSnvLen_t)sizeof(cfg_scratch), &cfg_scratch);

        if (rc == NVINTF_NOTFOUND)
        {
            continue;
        }

        if (rc != SUCCESS)
        {
            sel->readError = true;
            continue;
        }

        if (Cfg_SlotOk() == false)
        {
            continue; /* damaged or old format: may be overwritten */
        }

        if ((sel->found == false) || ((int32_t)(cfg_scratch.sequence - sel->sequence) > 0))
        {
            sel->sequence = cfg_scratch.sequence;
            sel->newest = i;
            sel->found = true;
        }
    }

    sel->next = (sel->found == true) ? (uint8_t)(1u - sel->newest) : 0u;
}

static bool Cfg_Save(const BmsConfig *c)
{
    Cfg_Selection sel;
    uint32_t sequence;
    uint16_t crc;

    Cfg_Select(&sel);

    if (sel.readError == true)
    {
        return false; /* never overwrite what could not be read */
    }

    sequence = (sel.found == true) ? (sel.sequence + 1u) : 1u;
    (void)memset(&cfg_scratch, 0, sizeof(cfg_scratch));
    cfg_scratch.version = BMS_CFG_VERSION;
    cfg_scratch.length = (uint16_t)sizeof(BmsConfig);
    cfg_scratch.sequence = sequence;
    cfg_scratch.values = *c;
    cfg_scratch.crc = Cfg_SlotCrc(&cfg_scratch);
    crc = cfg_scratch.crc;

    if (osal_snv_write((osalSnvId_t)(CFG_SLOT_FIRST + sel.next), (osalSnvLen_t)sizeof(cfg_scratch), &cfg_scratch) !=
        SUCCESS)
    {
        return false;
    }

    /* Read back: intact, this sequence, these values. */
    (void)memset(&cfg_scratch, 0, sizeof(cfg_scratch));

    if ((osal_snv_read((osalSnvId_t)(CFG_SLOT_FIRST + sel.next), (osalSnvLen_t)sizeof(cfg_scratch), &cfg_scratch) !=
         SUCCESS) ||
        (Cfg_SlotOk() == false) || (cfg_scratch.sequence != sequence) || (cfg_scratch.crc != crc) ||
        (memcmp(&cfg_scratch.values, c, sizeof(*c)) != 0))
    {
        return false;
    }

    cfg_sequence = sequence;

    return true;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

BmsThresholds_Source BmsConfig_Load(void)
{
    Cfg_Selection sel;

    cfg_state = BMS_CFG_IDLE;
    cfg_result = BMS_CFG_R_NONE;
    Cfg_Select(&sel);

    if ((sel.found == true) &&
        (osal_snv_read((osalSnvId_t)(CFG_SLOT_FIRST + sel.newest), (osalSnvLen_t)sizeof(cfg_scratch), &cfg_scratch) ==
         SUCCESS) &&
        (Cfg_SlotOk() == true))
    {
        cfg_live = cfg_scratch.values;
        cfg_sequence = cfg_scratch.sequence;
        cfg_source = (uint8_t)BMS_THRESHOLDS_FROM_NVM;
    }
    else
    {
        BmsConfig_Defaults(&cfg_live);
        cfg_sequence = 0u;
        cfg_source = (uint8_t)BMS_THRESHOLDS_FROM_DEFAULTS;
    }

    return (BmsThresholds_Source)cfg_source;
}

const BmsConfig *BmsConfig_Live(void)
{
    return &cfg_live;
}

const BmsConfig *BmsConfig_View(bool staged)
{
    return ((staged == true) && (cfg_state != BMS_CFG_IDLE)) ? &cfg_staged : &cfg_live;
}

BmsConfig_Answer BmsConfig_Write(uint8_t field, uint8_t index, const uint8_t *data, uint8_t len, uint32_t nowMs)
{
    const Cfg_FieldInfo *f;
    uint8_t *at;
    uint8_t size;
    int64_t value;
    uint32_t raw = 0u;
    uint8_t byte;

    if (field >= (uint8_t)BMS_CFG_FIELD_COUNT)
    {
        return BMS_CFG_ERR_ID;
    }

    f = &cfg_fields[field];

    if ((f->flags & CFG_ROFF) != 0u)
    {
        return BMS_CFG_ERR_DISABLED;
    }

    if (cfg_state == BMS_CFG_AWAITING)
    {
        return BMS_CFG_ERR_STATE; /* discard first: what was submitted is what gets confirmed */
    }

    if ((data == NULL) || (len == 0u) || (len > BMS_CFG_WRITE_MAX))
    {
        return BMS_CFG_ERR_LENGTH;
    }

    at = (uint8_t *)&cfg_staged + f->offset;

    if (f->kind == (uint8_t)CFG_STR)
    {
        /* index = byte offset; offset 0 starts the text afresh; the
         * terminator always stays inside the field. */
        if (((uint32_t)index + len) > (uint32_t)(f->count - 1u))
        {
            return BMS_CFG_ERR_LENGTH;
        }

        Cfg_StartEdit(nowMs);

        if (index == 0u)
        {
            (void)memset(at, 0, f->count);
        }

        (void)memcpy(at + index, data, len);

        return BMS_CFG_OK;
    }

    size = Cfg_Size(f->kind);

    if ((len != size) || (index >= f->count))
    {
        return (index >= f->count) ? BMS_CFG_ERR_ID : BMS_CFG_ERR_LENGTH;
    }

    for (byte = 0u; byte < size; byte++)
    {
        raw |= (uint32_t)data[byte] << (8u * byte);
    }

    value = (f->kind == (uint8_t)CFG_I8)    ? (int64_t)(int8_t)raw
            : (f->kind == (uint8_t)CFG_I16) ? (int64_t)(int16_t)raw
            : (f->kind == (uint8_t)CFG_I32) ? (int64_t)(int32_t)raw
                                            : (int64_t)raw;

    if ((value < f->min) || (value > f->max))
    {
        return BMS_CFG_ERR_RANGE;
    }

    Cfg_StartEdit(nowMs);
    (void)memcpy(at + (index * size), data, size);

    return BMS_CFG_OK;
}

BmsConfig_Answer BmsConfig_Submit(const BmsThresholds *t, uint32_t nowMs)
{
    if (cfg_state != BMS_CFG_EDITING)
    {
        return BMS_CFG_ERR_STATE;
    }

    if (BmsConfig_Valid(&cfg_staged, t) == false)
    {
        cfg_result = BMS_CFG_R_INVALID;

        return BMS_CFG_ERR_RANGE; /* stays EDITING: fix the field and submit again */
    }

    cfg_state = BMS_CFG_AWAITING;
    cfg_since = nowMs;
    cfg_released = false;

    return BMS_CFG_OK;
}

void BmsConfig_Discard(void)
{
    if (cfg_state != BMS_CFG_IDLE)
    {
        cfg_state = BMS_CFG_IDLE;
        cfg_result = BMS_CFG_R_DISCARDED;
    }
}

bool BmsConfig_Step(uint32_t nowMs, uint16_t buttonSeconds, bool connected)
{
    switch (cfg_state)
    {
        case BMS_CFG_EDITING:
            if (Cfg_Reached(nowMs, cfg_since, BMS_CFG_EDIT_IDLE_MS) == true)
            {
                cfg_state = BMS_CFG_IDLE;
                cfg_result = BMS_CFG_R_DISCARDED;
            }

            return false;

        case BMS_CFG_AWAITING:
            /* As the state chart: a confirmation needs the link that asked for it. */
            if (connected == false)
            {
                cfg_state = BMS_CFG_IDLE;
                cfg_result = BMS_CFG_R_DISCARDED;

                return false;
            }

            if (buttonSeconds == 0u)
            {
                cfg_released = true; /* a hold must start after the submit */
            }

            if ((cfg_released == true) && (buttonSeconds >= BMS_CFG_CONFIRM_HOLD_S))
            {
                cfg_state = BMS_CFG_IDLE;

                if (Cfg_Save(&cfg_staged) == false)
                {
                    cfg_result = BMS_CFG_R_SAVE_FAILED;

                    return false;
                }

                cfg_live = cfg_staged;
                cfg_source = (uint8_t)BMS_THRESHOLDS_FROM_NVM;
                cfg_result = BMS_CFG_R_CONFIRMED;

                return true;
            }

            if (Cfg_Reached(nowMs, cfg_since, BMS_CFG_CONFIRM_MS) == true)
            {
                cfg_state = BMS_CFG_IDLE;
                cfg_result = BMS_CFG_R_EXPIRED;
            }

            return false;

        case BMS_CFG_IDLE:
        default:
            return false;
    }
}

bool BmsConfig_Awaiting(void)
{
    return (cfg_state == BMS_CFG_AWAITING);
}

void BmsConfig_GetStatus(BmsConfig_Status *out, uint32_t nowMs)
{
    uint32_t elapsed;

    if (out == NULL)
    {
        return;
    }

    out->sequence = cfg_sequence;
    out->crc = BmsCrc16(&cfg_live, sizeof(cfg_live));
    out->state = (uint8_t)cfg_state;
    out->result = (uint8_t)cfg_result;
    out->source = cfg_source;
    out->secondsLeft = 0u;

    if (cfg_state == BMS_CFG_AWAITING)
    {
        elapsed = nowMs - cfg_since;
        out->secondsLeft =
            (elapsed >= BMS_CFG_CONFIRM_MS) ? 0u : (uint8_t)((BMS_CFG_CONFIRM_MS - elapsed + 999u) / 1000u);
    }
}
