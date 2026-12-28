/**
 * @file  bms_config.c
 * @brief Device configuration record (see bms_config.h). BLE task only.
 *
 *   Boot: BmsConfig_Load()                       Change over BLE:
 *
 *   slot A and slot B in NV                      0x19 BmsConfig_Write()  one field, range checked
 *        |  CRC, version, ranges                       |                 -> cfg_staged (a copy)
 *   the newer valid one, converted if old        0x1A 1 BmsConfig_Submit()  all rules checked, 12 s to confirm
 *        |          none: factory defaults             |
 *   cfg_live  <------------------------------------ BmsConfig_Step(): the state chart is in Configuration
 *        |        Cfg_Save(): write the OTHER slot,     confirmation. Time over or link lost: dropped
 *        v        read back, compare, then use it
 *   BmsConfig_Live(): read by everyone, changed only here
 *
 *   Two slots: a power cut while writing one leaves the other, so there is always a complete record.
 */
#include "bms_config.h"
#include "1_Init/bms_version.h"

#include <string.h>

#include "ti/common/nv/nvintf.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

#include "bms_crc.h"
#include "bms_current_cal.h"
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
#define CFG_SHUNT_DEFAULT        (1100u) /* 110 uOhm = BMS_AFE_SHUNT_UOHM (bq76952_sm.h) */
#define CFG_NTC_R25_MIN          (1000u)
#define CFG_NTC_R25_MAX          (50000u)
#define CFG_NTC_OFFSET_C         (20)
#define CFG_COV_WARN_MIN_MV      (2000u)
#define CFG_COV_WARN_MAX_MV      (4500u)
#define CFG_CUV_WARN_MIN_MV      (2000u)
#define CFG_CUV_WARN_MAX_MV      (4500u)
#define CFG_TEMP_WARN_MIN_DC     (-400)
#define CFG_TEMP_WARN_MAX_DC     (1200)
#define CFG_POV_WARN_MIN_10MV    (1u)
#define CFG_POV_WARN_MAX_10MV    (7200u)
#define CFG_PUV_WARN_MIN_10MV    (1u)
#define CFG_PUV_WARN_MAX_10MV    (6500u)
#define CFG_WARN_DELAY_MAX_MS    (60000u)

/* NV: two alternating slots. */
#define CFG_SLOT_FIRST        (BMS_NV_CONFIG_A)
#define CFG_SLOTS             (2u)
#define CFG_SLOT_VERSION      (6u)
#define CFG_CUSTOM_OCV_MIN_MV (2000u)
#define CFG_CUSTOM_OCV_MAX_MV (4600u)

_Static_assert(sizeof(BmsConfig) == 172u, "config record is 172 bytes on the wire");
_Static_assert(offsetof(BmsConfig, cellOffsetMv) == 36u, "config layout");
_Static_assert(offsetof(BmsConfig, ntcOffsetC) == 82u, "config layout");
_Static_assert(BMS_CFG_F_NTC_MASK == 23u && offsetof(BmsConfig, ntcEnabledMask) == 88u, "BLE NTC count");
_Static_assert(offsetof(BmsConfig, chemistry) == 90u, "config layout");
_Static_assert(offsetof(BmsConfig, password) == 136u, "config layout");
_Static_assert(offsetof(BmsConfig, covWarnMv) == 154u, "config layout");
_Static_assert(offsetof(BmsConfig, flightLogEnabled) == 170u, "config layout");
_Static_assert(offsetof(BmsConfig, buildMode) == 171u, "config layout");
_Static_assert(BMS_CFG_F_FLIGHT_LOG_ENABLED == 38u, "field 38 id");
_Static_assert(BMS_CFG_F_BUILD_MODE == 39u, "field 39 id");
_Static_assert((BMS_NV_CONFIG_B - BMS_NV_CONFIG_A + 1) == CFG_SLOTS, "config NV slots");

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

/* Element type of a field, for range checks and BLE writes (little endian). */
typedef enum
{
    CFG_U8,  /* 1 byte unsigned           */
    CFG_U16, /* 2 bytes unsigned          */
    CFG_U32, /* 4 bytes unsigned          */
    CFG_I8,  /* 1 byte signed             */
    CFG_I16, /* 2 bytes signed            */
    CFG_I32, /* 4 bytes signed            */
    CFG_STR  /* text: count bytes incl. the terminator */
} Cfg_Kind;

#define CFG_ROFF (1u << 0) /* write disabled in this build */

/* One row of the field table: where the field is and what it may hold. */
typedef struct
{
    uint8_t offset; /* byte offset in BmsConfig (all < 152, fits 8 bits) */
    uint8_t kind;   /* Cfg_Kind                                          */
    uint8_t count;  /* elements (bytes for strings) */
    uint8_t flags;  /* CFG_ROFF                                          */
    int32_t min;    /* smallest allowed element value                    */
    int32_t max;    /* largest allowed element value                     */
} Cfg_FieldInfo;

/* NV V6: 8 B header + 172 B BmsConfig + 2 B packGain + 42 B customOcvMv + 1 B valid + 1 B pad + 2 B CRC = 228 B. */
typedef struct
{
    uint16_t version;                                /* CFG_SLOT_VERSION: V1..V5 migrate automatically */
    uint16_t length;                                 /* sizeof(BmsConfig) for V5/V6                    */
    uint32_t sequence;                               /* generation: the higher valid slot is newest    */
    BmsConfig values;                                /* the 172-byte config record                     */
    uint16_t packGain;                               /* AFE Pack Gain; 0 = factory trim (was reserved) */
    uint16_t customOcvMv[BMS_CFG_CUSTOM_OCV_POINTS]; /* V6: 21-point custom OCV curve (5% steps)       */
    uint8_t customOcvValid;                          /* V6: 1 if customOcvMv is valid, else 0          */
    uint8_t customPad;                               /* zero; keeps struct 4-byte aligned              */
    uint16_t crc;                                    /* CRC16 over the 226 bytes before it             */
} Cfg_Slot;

typedef struct
{
    uint16_t version;
    uint16_t length;
    uint32_t sequence;
    BmsConfig values;
    uint16_t reserved;
    uint16_t crc;
} Cfg_SlotV5;

typedef struct
{
    uint16_t version;
    uint16_t length;
    uint32_t sequence;
    uint8_t values[152];
    uint16_t reserved;
    uint16_t crc;
} Cfg_SlotV2;

typedef struct
{
    uint16_t version;
    uint16_t length;
    uint32_t sequence;
    uint8_t values[156];
    uint16_t reserved;
    uint16_t crc;
} Cfg_SlotV3;

_Static_assert(sizeof(Cfg_SlotV2) == 164u && offsetof(Cfg_SlotV2, crc) == 162u, "config v2 slot layout");
_Static_assert(sizeof(Cfg_SlotV3) == 168u && offsetof(Cfg_SlotV3, crc) == 166u, "config v3 slot layout");
_Static_assert(sizeof(Cfg_SlotV5) == 184u && offsetof(Cfg_SlotV5, crc) == 182u, "config v5 slot layout");
_Static_assert(sizeof(Cfg_Slot) == 228u && offsetof(Cfg_Slot, crc) == 226u, "config slot layout");

/* Field table row from a BmsConfig member name. */
#define F(member, kind, count, flags, lo, hi)                                                                          \
    {(uint8_t)offsetof(BmsConfig, member), (uint8_t)(kind), (uint8_t)(count), (uint8_t)(flags), (lo), (hi)}

#if (BMS_CFG_SHUNT_CAL_ENABLE == 1)
#define CFG_SHUNT_FLAGS (0u) /* shunt calibration writable */
#else
#define CFG_SHUNT_FLAGS (CFG_ROFF) /* no shunt on this board: read only (user) */
#endif

/* Order = BmsConfig_Field (the BLE field ids). Ranges from the old firmware. */
static const Cfg_FieldInfo cfg_fields[BMS_CFG_FIELD_COUNT] = {
    F(chemistry, CFG_STR, BMS_CFG_CHEMISTRY_LEN, 0u, 0, 0),
    F(cellCount, CFG_U8, 1u, 0u, BMS_BOARD_CELLS_MIN, BMS_BOARD_CELLS_MAX),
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
    F(password, CFG_STR, BMS_CFG_PASSWORD_LEN, 0u, 0, 0),
    F(cellOffsetMv, CFG_I16, BMS_CFG_CELLS, CFG_ROFF, -CFG_CELL_OFFSET_MV, CFG_CELL_OFFSET_MV),
    F(packOffsetMv, CFG_I16, 1u, CFG_ROFF, -CFG_PACK_OFFSET_MV, CFG_PACK_OFFSET_MV),
    F(shuntUohmX10, CFG_U16, 1u, CFG_SHUNT_FLAGS, CFG_SHUNT_MIN, CFG_SHUNT_MAX),
    F(currentCalClampMa, CFG_I32, 1u, CFG_SHUNT_FLAGS, 1, INT32_MAX),
    F(currentCalAfeMa, CFG_I32, 1u, CFG_SHUNT_FLAGS, 1, INT32_MAX),
    F(ntcNominalR, CFG_U16, BMS_CFG_NTCS, 0u, CFG_NTC_R25_MIN, CFG_NTC_R25_MAX),
    F(ntcOffsetC, CFG_I8, BMS_CFG_NTCS, CFG_ROFF, -CFG_NTC_OFFSET_C, CFG_NTC_OFFSET_C),
    F(ntcEnabledMask, CFG_U8, 1u, 0u, 0, BMS_CFG_NTCS), /* Stored count, including legacy zero. */
    F(cellIrMilliOhm, CFG_U16, 1u, 0u, 0, 0xFFFF),
    F(activeStartMv, CFG_U8, 1u, 0u, 1, 255),
    F(activeStopMv, CFG_U8, 1u, 0u, 1, 255),
    F(passiveStopMv, CFG_U8, 1u, 0u, 1, 255),
    F(protRecoveryMs, CFG_U16, 1u, 0u, 0, 65000),
    F(otDelayMs, CFG_U16, 1u, 0u, 0, 65000),
    F(covWarnMv, CFG_U16, 1u, 0u, CFG_COV_WARN_MIN_MV, CFG_COV_WARN_MAX_MV),
    F(cuvWarnMv, CFG_U16, 1u, 0u, CFG_CUV_WARN_MIN_MV, CFG_CUV_WARN_MAX_MV),
    F(otWarnDc, CFG_I16, 1u, 0u, CFG_TEMP_WARN_MIN_DC, CFG_TEMP_WARN_MAX_DC),
    F(utWarnDc, CFG_I16, 1u, 0u, CFG_TEMP_WARN_MIN_DC, CFG_TEMP_WARN_MAX_DC),
    F(povWarn10mV, CFG_U16, 1u, 0u, CFG_POV_WARN_MIN_10MV, CFG_POV_WARN_MAX_10MV),
    F(puvWarn10mV, CFG_U16, 1u, 0u, CFG_PUV_WARN_MIN_10MV, CFG_PUV_WARN_MAX_10MV),
    F(warnDetectMs, CFG_U16, 1u, 0u, 0, CFG_WARN_DELAY_MAX_MS),
    F(warnRecoveryMs, CFG_U16, 1u, 0u, 0, CFG_WARN_DELAY_MAX_MS),
    F(flightLogEnabled, CFG_U8, 1u, 0u, 0, 1),
    F(buildMode, CFG_U8, 1u, 0u, BMS_BUILD_MODE, BMS_BUILD_MODE),
};

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsConfig cfg_live;          /* the record in use                      */
static BmsConfig cfg_staged;        /* BLE writes go here until confirmed      */
static uint16_t cfg_packGain;       /* AFE Pack Gain in use, 0 = factory trim  */
static uint16_t cfg_stagedPackGain; /* staged with cfg_staged                  */
static uint16_t cfg_customOcvMv[BMS_CFG_CUSTOM_OCV_POINTS];
static uint8_t cfg_customOcvValid;
static uint32_t cfg_sequence;       /* NV generation of cfg_live (0 = defaults) */
static uint8_t cfg_source;          /* BmsThresholds_Source numbering          */
static BmsConfig_State cfg_state;   /* IDLE / EDITING / AWAITING               */
static BmsConfig_Result cfg_result; /* result of the last staged change        */
static uint32_t cfg_since;          /* editing: last write; awaiting: submit time */
#if BMS_CFG_REQUIRE_SW1_CONFIRM
#endif

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

/**
 * @brief Wrap-safe elapsed time comparison on 32-bit uptime millisecond counters.
 *
 * @param[in] now    Current uptime milliseconds.
 * @param[in] since  Start timestamp latched when edit or submit began.
 * @param[in] span   Required duration in milliseconds before expiry.
 *
 * @return true if at least @p span ms have elapsed since @p since.
 */
static bool Cfg_Reached(uint32_t now, uint32_t since, uint32_t span)
{
    return ((uint32_t)(now - since) >= span);
}

/**
 * @brief Return byte width of a field element kind (1, 2, or 4 bytes).
 */
static uint8_t Cfg_Size(uint8_t kind)
{
    switch (kind)
    {
        case CFG_U8:
        case CFG_I8:
        case CFG_STR: /* per character */
            return 1u;
        case CFG_U16:
        case CFG_I16:
            return 2u;
        default: /* CFG_U32, CFG_I32 */
            return 4u;
    }
}

/**
 * @brief Decode little-endian byte span into an unsigned 32-bit raw scalar without alignment assumptions.
 *
 * @param[in] at    Pointer to field bytes inside BmsConfig or incoming BLE command buffer.
 * @param[in] size  Element width in bytes (1, 2, or 4).
 *
 * @return Zero-extended 32-bit value ready for Cfg_InRange().
 */
static uint32_t Cfg_UnpackRaw(const uint8_t *at, uint8_t size)
{
    uint32_t raw = 0u;
    uint8_t byte;

    /* Assemble little-endian bytes iteratively on any alignment. */
    for (byte = 0u; byte < size; byte++)
    {
        raw |= (uint32_t)at[byte] << (8u * byte);
    }

    return raw;
}

/**
 * @brief Validate a decoded scalar raw element against its field descriptor bounds in 32-bit arithmetic.
 *
 * @param[in] f    Field metadata row from cfg_fields[].
 * @param[in] raw  Decoded little-endian raw bits returned by Cfg_UnpackRaw().
 *
 * @return true if the element lies within [f->min, f->max].
 */
static bool Cfg_InRange(const Cfg_FieldInfo *f, uint32_t raw)
{
    int32_t val;

    /* Unsigned kinds fit directly in uint32_t bounds comparisons (all mins >= 0). */
    if ((f->kind == (uint8_t)CFG_U8) || (f->kind == (uint8_t)CFG_U16) || (f->kind == (uint8_t)CFG_U32))
    {
        return (raw >= (uint32_t)f->min) && (raw <= (uint32_t)f->max);
    }

    /* Sign-extend signed kinds into 32-bit signed integers before comparing against table bounds. */
    val = (f->kind == (uint8_t)CFG_I8)    ? (int32_t)(int8_t)raw
          : (f->kind == (uint8_t)CFG_I16) ? (int32_t)(int16_t)raw
                                          : (int32_t)raw;

    return (val >= f->min) && (val <= f->max);
}

/**
 * @brief Seed staged configuration buffer on first write and restart 60 s idle edit timer.
 */
static void Cfg_StartEdit(uint32_t nowMs)
{
    /* Clone live record once when entering EDITING so untouched fields persist verbatim. */
    if (cfg_state == BMS_CFG_IDLE) /* first write: start from the live record */
    {
        cfg_staged = cfg_live;
        cfg_stagedPackGain = cfg_packGain;
        cfg_state = BMS_CFG_EDITING;
    }

    cfg_since = nowMs; /* the 60 s idle timer restarts on every write */
}

/**
 * @brief Validate a fixed-width NUL-terminated printable ASCII string field.
 */
static bool Cfg_TextOk(const char *text, uint8_t size)
{
    uint8_t i;

    for (i = 0u; i < size; i++)
    {
        if (text[i] == '\0') /* terminated inside the field */
        {
            return true;
        }

        if ((text[i] < 0x20) || (text[i] > 0x7E)) /* control or non-ASCII */
        {
            return false;
        }
    }

    return false; /* no terminator: would read past the field */
}

/*============================================================================*/
/*                              DEFAULTS, CHECKS                              */
/*============================================================================*/

/**
 * @brief Populate default staged Active/Passive delta thresholds (120 / 50 / 10 mV).
 */
static void Cfg_BalanceDefaults(BmsConfig *c)
{
    c->activeStartMv = 120u;
    c->activeStopMv = 50u;
    c->passiveStopMv = 10u;
}

/* Uncalibrated shunt: the build default and a neutral calibration pair (1 mA reads as 1 mA). */
static void Cfg_ShuntDefaults(BmsConfig *c)
{
    c->shuntUohmX10 = CFG_SHUNT_DEFAULT;
    c->currentCalClampMa = 1;
    c->currentCalAfeMa = 1;
}

static void Cfg_ProtTimingDefaults(BmsConfig *c)
{
    c->protRecoveryMs = 10000u; /* 10,000 ms (10 s) BQ76952 Protections:Recovery:Time (0x92AF) */
    c->otDelayMs = 10000u;      /* 10,000 ms (10 s) BQ76952 Protections:OTC:Delay (0x929B)      */
}

/**
 * @brief Populate default warning thresholds (slow buzzer watch-out band).
 */
static void Cfg_WarnDefaults(BmsConfig *c)
{
    c->covWarnMv = 4360u;                                      /* 4.36 V (between 4.35 V clear and 4.40 V trip) */
    c->cuvWarnMv = 3000u;                                      /* 3.00 V                                        */
    c->otWarnDc = 550;                                         /* 55.0 degC                                     */
    c->utWarnDc = 50;                                          /*  5.0 degC                                     */
    c->povWarn10mV = (uint16_t)(436u * BMS_CFG_DEFAULT_CELLS); /* 4.36 V per cell            */
    c->puvWarn10mV = (uint16_t)(300u * BMS_CFG_DEFAULT_CELLS); /* 3.00 V per cell            */
    c->warnDetectMs = 2000u;                                   /* 2.0 s warning detection debounce              */
    c->warnRecoveryMs = 2000u;                                 /* 2.0 s warning recovery debounce               */
}

/**
 * @brief Fill caller BmsConfig with proven factory-default pack parameters.
 *
 * @param[out] out  Caller config structure (cfg_live on blank store or test caller).
 */
void BmsConfig_Defaults(BmsConfig *out)
{
    uint8_t i;

    /* The old firmware's defaults (BSW/CONFIG/bms_config.c). */
    (void)memset(out, 0, sizeof(*out));                    /* reserved and unset fields 0 */
    (void)memcpy(out->chemistry, BMS_BOARD_CHEMISTRY, 4u); /* terminator from the memset  */
    out->cellCount = (uint8_t)BMS_CFG_DEFAULT_CELLS;

    out->capacityMah = BMS_BOARD_CAPACITY_MAH;
    out->maxChargeCurrentMa = 35000u; /* informational (no shunt)    */

    out->maxDischargeCurrentMa = 110000u;
    Cfg_BalanceDefaults(out);
    Cfg_ProtTimingDefaults(out);
    Cfg_WarnDefaults(out);
    out->balStartMv = 50u; /* spread-based levelling is disabled */
    out->balStopMv = 20u;

    out->balMarginMv = 8u;

    out->balMinCellMv = 3400u;
    out->storageMv = 3800u;       /* per cell                    */
    out->autoStorageMinutes = 0u; /* auto storage off            */
    /* 4.35 V and 3.35 V per cell. */
    out->lvl1LandingDv = (uint16_t)(((261u * BMS_CFG_DEFAULT_CELLS) + 3u) / 6u);
    out->lvl2LandingDv = (uint16_t)(((201u * BMS_CFG_DEFAULT_CELLS) + 3u) / 6u);

    (void)memcpy(out->deviceName, "VouwlBatt", 9u);     /* GAP name + scan response */
    (void)memcpy(out->batteryId, "VOUWL_Batt_01", 13u); /* 13 chars + terminator  */
    out->shuntUohmX10 = CFG_SHUNT_DEFAULT;              /* 110 uOhm (0.11 mOhm)            */
    out->currentCalClampMa = 1;                         /* gain 1: 1 mA reads as 1 mA      */
    out->currentCalAfeMa = 1;

    for (i = 0u; i < BMS_CFG_NTCS; i++) /* six 10 kOhm thermistors */
    {
        out->ntcNominalR[i] = 10000u;
    }

    out->ntcEnabledMask = BMS_CFG_NTCS;       /* NTC1..NTC6, 0x3F in 0xAA. */
    out->flightLogEnabled = 0u;               /* v6: flight logs off by default (0 = off, 1 = on) */
    out->buildMode = (uint8_t)BMS_BUILD_MODE; /* v6: 1 = voltage build, 2 = current build */
}

/**
 * @brief Validate every field range, ASCII string, balancing monotonicity, and NV threshold cross-rules.
 *
 * @param[in] c  Candidate BmsConfig record to verify.
 * @param[in] t  Active BmsThresholds record for storageMv > cuvTripMv check (or NULL).
 *
 * @return true when all per-field and cross-field safety invariants pass.
 */
bool BmsConfig_Valid(const BmsConfig *c, const BmsThresholds *t)
{
    uint8_t field;          /* field id                 */
    uint8_t index;          /* element within the field */
    const Cfg_FieldInfo *f; /* its table row            */

    if (c == NULL)
    {
        return false;
    }

    for (field = 0u; field < (uint8_t)BMS_CFG_FIELD_COUNT; field++) /* every field against its row */
    {
        f = &cfg_fields[field];

        if (f->kind == (uint8_t)CFG_STR) /* text: printable and terminated */
        {
            if (Cfg_TextOk((const char *)c + f->offset, f->count) == false)
            {
                return false;
            }

            continue;
        }

        {
            uint8_t size = Cfg_Size(f->kind);
            const uint8_t *base = (const uint8_t *)c + f->offset;

            for (index = 0u; index < f->count; index++) /* numbers: every element in range */
            {
                if (Cfg_InRange(f, Cfg_UnpackRaw(base + (index * size), size)) == false)
                {
                    return false;
                }
            }
        }
    }

    /* Cross-field rules of the old firmware, plus warning band ordering. */
    if ((strncmp(c->deviceName, BMS_CFG_NAME_PREFIX, sizeof(BMS_CFG_NAME_PREFIX) - 1u) != 0) ||
        (c->balStopMv >= c->balStartMv) || c->activeStartMv <= c->activeStopMv || c->activeStopMv <= c->passiveStopMv ||
        (c->cuvWarnMv >= c->covWarnMv) || (c->utWarnDc >= c->otWarnDc) || (c->puvWarn10mV >= c->povWarn10mV))
    {
        return false;
    }

    /* Gain between 0.25 and 4 without 64-bit math (both values validated >= 1 above). */
    if (((uint32_t)c->currentCalClampMa <= (((uint32_t)c->currentCalAfeMa - 1u) >> 2)) ||
        ((uint32_t)c->currentCalAfeMa <= (((uint32_t)c->currentCalClampMa - 1u) >> 2)))
    {
        return false;
    }

    /* Storage must sit above the undervoltage trip, or reaching it trips CUV. */
    if ((t != NULL) && (c->storageMv <= t->cuvTripMv))
    {
        return false;
    }

    return true;
}

/*============================================================================*/
/*                                   NV                                       */
/*============================================================================*/

/**
 * @brief Compute 16-bit CCITT CRC over bytes 0..161 of NV config slot @p slot.
 */
static uint16_t Cfg_SlotCrc(const Cfg_Slot *slot)
{
    return BmsCrc16(slot, offsetof(Cfg_Slot, crc));
}

typedef struct
{
    uint32_t sequence; /* of the newest valid slot */
    uint8_t newest;    /* its index */
    uint8_t next;      /* slot to write: never the newest valid one */
    bool found;        /* at least one valid slot                    */
    bool readError;    /* a slot could not be read (NV error)        */
} Cfg_Selection;

/**
 * @brief Verify length, CRC16, version migration (V1->V2), and all value ranges inside @p slot.
 */
static bool Cfg_CustomOcvValid(const uint16_t mv[BMS_CFG_CUSTOM_OCV_POINTS])
{
    uint8_t i;

    for (i = 0u; i < BMS_CFG_CUSTOM_OCV_POINTS; i++)
    {
        if ((mv[i] < CFG_CUSTOM_OCV_MIN_MV) || (mv[i] > CFG_CUSTOM_OCV_MAX_MV))
        {
            return false;
        }
        if ((i > 0u) && (mv[i] <= mv[i - 1u]))
        {
            return false;
        }
    }

    return true;
}

static bool Cfg_SlotOk(Cfg_Slot *slot)
{
    if (slot->crc != Cfg_SlotCrc(slot))
    {
        return false;
    }

    /* Migrate V1/V2 (152 B), V3/V4 (156 B), and V5 (172 B) NV records cleanly inside Cfg_Slot. */
    if (slot->version == 1u)
    {
        BmsConfig *v = &slot->values;
        if ((slot->length != 152u) || v->activeStartMv || v->activeStopMv || v->passiveStopMv || v->protRecoveryMs ||
            v->otDelayMs)
        {
            return false;
        }
        Cfg_BalanceDefaults(v); /* Convert the validated V1 copy in RAM. */
        Cfg_ProtTimingDefaults(v);
        Cfg_ShuntDefaults(v);
        Cfg_WarnDefaults(v);
        v->flightLogEnabled = 0u;
    }
    else if (slot->version == 2u)
    {
        BmsConfig *v = &slot->values;
        if ((slot->length != 152u) || v->protRecoveryMs || v->otDelayMs)
        {
            return false;
        }
        Cfg_ProtTimingDefaults(v);
        Cfg_ShuntDefaults(v);
        Cfg_WarnDefaults(v);
        v->flightLogEnabled = 0u;
    }
    else if (((slot->version == 3u) || (slot->version == 4u)) && (slot->length == 156u))
    {
        BmsConfig *v = &slot->values;
        if (v->covWarnMv != 0u) /* v3/v4 reserved[2] occupied covWarnMv slot as 0 */
        {
            return false;
        }
        Cfg_WarnDefaults(v);
        v->flightLogEnabled = 0u;
    }
    else if ((slot->version == 5u) && (slot->length == sizeof(BmsConfig)))
    {
        /* V5 172 B record: customOcvMv/Valid zeroed; v6 bytes default below. */
    }
    else if ((slot->version != CFG_SLOT_VERSION) || (slot->length != sizeof(BmsConfig)))
    {
        return false;
    }

    if (slot->values.buildMode == 0u)
    {
        /* Legacy V5 or early V6 slot with spare bytes [170..171] = {0, 0}. */
        slot->values.flightLogEnabled = 0u;
    }
    /* The algorithm is fixed by the build. A record saved by the other build (or by a firmware that could
     * switch) keeps every other field; only this one shows what the board really runs now. */
    slot->values.buildMode = (uint8_t)BMS_BUILD_MODE;
    /* Voltage and NTC trim calibration removed; zero any legacy stored trims in RAM. */
    (void)memset(slot->values.cellOffsetMv, 0, sizeof(slot->values.cellOffsetMv));
    slot->values.packOffsetMv = 0;
    (void)memset(slot->values.ntcOffsetC, 0, sizeof(slot->values.ntcOffsetC));

    if (((slot->packGain != 0u) && (slot->version != CFG_SLOT_VERSION)) || (slot->customPad != 0u) ||
        (slot->customOcvValid > 1u))
    {
        return false;
    }

    if (slot->customOcvValid == 1u)
    {
        if (Cfg_CustomOcvValid(slot->customOcvMv) == false)
        {
            return false;
        }
    }
    else
    {
        uint8_t i;
        for (i = 0u; i < BMS_CFG_CUSTOM_OCV_POINTS; i++)
        {
            if (slot->customOcvMv[i] != 0u)
            {
                return false;
            }
        }
    }

#if BMS_BOARD_CELLS == 12u
    /* A CRC-validated 14S record may carry credentials, sensor settings and
     * custom OCV data. Retain them and translate the old factory pack defaults
     * in RAM. User-edited warning and landing limits are kept verbatim. */
    if (slot->values.cellCount == 14u)
    {
        BmsConfig *v = &slot->values;
        v->cellCount = BMS_CFG_DEFAULT_CELLS;
        if (v->povWarn10mV == 6104u)
        {
            v->povWarn10mV = 5232u;
        }
        if (v->puvWarn10mV == 4200u)
        {
            v->puvWarn10mV = 3600u;
        }
        if (v->lvl1LandingDv == 609u)
        {
            v->lvl1LandingDv = 522u;
        }
        if (v->lvl2LandingDv == 469u)
        {
            v->lvl2LandingDv = 402u;
        }
    }
#endif

    if (slot->values.ntcEnabledMask > BMS_CFG_NTCS)
    {
        /* The BLE count enables the first N sensors. Cover the highest legacy
         * channel so a sparse mask (e.g. bits 0, 2 and 4) retains channel 5. */
        uint8_t m = (uint8_t)(slot->values.ntcEnabledMask & ((1u << BMS_CFG_NTCS) - 1u));
        uint8_t count = 0u;
        while (m != 0u)
        {
            count++;
            m >>= 1u;
        }
        slot->values.ntcEnabledMask = count;
    }

    return BmsConfig_Valid(&slot->values, NULL);
}

/**
 * @brief Read one NV slot, migrating valid V1..V5 images into V6 Cfg_Slot.
 */
static int Cfg_ReadMigrated(uint8_t slotIndex, Cfg_Slot *scratch)
{
    osalSnvId_t id = (osalSnvId_t)(CFG_SLOT_FIRST + slotIndex);
    int rc = (int)osal_snv_read(id, (osalSnvLen_t)sizeof(*scratch), scratch);

    if (rc == NVINTF_NOTFOUND)
    {
        return rc;
    }

    if (rc != SUCCESS)
    {
        union
        {
            Cfg_SlotV5 v5;
            Cfg_SlotV3 v3;
            Cfg_SlotV2 v2;
        } leg;

        if ((osal_snv_read(id, (osalSnvLen_t)sizeof(leg.v5), &leg.v5) == SUCCESS) && (leg.v5.version == 5u) &&
            (leg.v5.length == sizeof(BmsConfig)) && (leg.v5.crc == BmsCrc16(&leg.v5, offsetof(Cfg_SlotV5, crc))))
        {
            (void)memset(scratch, 0, sizeof(*scratch));
            (void)memcpy(scratch, &leg.v5, offsetof(Cfg_SlotV5, crc));
            scratch->crc = Cfg_SlotCrc(scratch);
            return SUCCESS;
        }

        if ((osal_snv_read(id, (osalSnvLen_t)sizeof(leg.v3), &leg.v3) == SUCCESS) &&
            ((leg.v3.version == 3u) || (leg.v3.version == 4u)) && (leg.v3.length == 156u) &&
            (leg.v3.crc == BmsCrc16(&leg.v3, offsetof(Cfg_SlotV3, crc))))
        {
            (void)memset(scratch, 0, sizeof(*scratch));
            (void)memcpy(scratch, &leg.v3, 8u + 156u);
            scratch->crc = Cfg_SlotCrc(scratch);
            return SUCCESS;
        }

        if ((osal_snv_read(id, (osalSnvLen_t)sizeof(leg.v2), &leg.v2) == SUCCESS) &&
            ((leg.v2.version == 1u) || (leg.v2.version == 2u)) && (leg.v2.length == 152u) &&
            (leg.v2.crc == BmsCrc16(&leg.v2, offsetof(Cfg_SlotV2, crc))))
        {
            (void)memset(scratch, 0, sizeof(*scratch));
            (void)memcpy(scratch, &leg.v2, 8u + 152u);
            scratch->crc = Cfg_SlotCrc(scratch);
            return SUCCESS;
        }

        return rc;
    }

    if ((scratch->version == 5u) && (scratch->length == sizeof(BmsConfig)))
    {
        Cfg_SlotV5 v5;
        (void)memcpy(&v5, scratch, sizeof(v5));
        if (v5.crc == BmsCrc16(&v5, offsetof(Cfg_SlotV5, crc)))
        {
            (void)memset(scratch, 0, sizeof(*scratch));
            (void)memcpy(scratch, &v5, offsetof(Cfg_SlotV5, crc));
            scratch->crc = Cfg_SlotCrc(scratch);
        }
    }
    else if (((scratch->version == 3u) || (scratch->version == 4u)) && (scratch->length == 156u))
    {
        Cfg_SlotV3 v3;
        (void)memcpy(&v3, scratch, sizeof(v3));
        if (v3.crc == BmsCrc16(&v3, offsetof(Cfg_SlotV3, crc)))
        {
            (void)memset(scratch, 0, sizeof(*scratch));
            (void)memcpy(scratch, &v3, 8u + 156u);
            scratch->crc = Cfg_SlotCrc(scratch);
        }
    }
    else if (((scratch->version == 1u) || (scratch->version == 2u)) && (scratch->length == 152u))
    {
        Cfg_SlotV2 v2;
        (void)memcpy(&v2, scratch, sizeof(v2));
        if (v2.crc == BmsCrc16(&v2, offsetof(Cfg_SlotV2, crc)))
        {
            (void)memset(scratch, 0, sizeof(*scratch));
            (void)memcpy(scratch, &v2, 8u + 152u);
            scratch->crc = Cfg_SlotCrc(scratch);
        }
    }

    return SUCCESS;
}

/**
 * @brief Read both alternating config NV slots (A/B) and pick newest valid copy + next write slot.
 */
static void Cfg_Select(Cfg_Selection *sel, Cfg_Slot *scratch)
{
    uint8_t i; /* slot 0 or 1          */
    int rc;    /* NV read status       */

    (void)memset(sel, 0, sizeof(*sel));

    for (i = 0u; i < CFG_SLOTS; i++)
    {
        rc = Cfg_ReadMigrated(i, scratch);

        if (rc == NVINTF_NOTFOUND) /* never written */
        {
            continue;
        }

        if (rc != SUCCESS) /* NV error: the save refuses to overwrite anything */
        {
            sel->readError = true;
            continue;
        }

        if (Cfg_SlotOk(scratch) == false)
        {
            continue; /* damaged or old format: may be overwritten */
        }

        if ((sel->found == false) || ((int32_t)(scratch->sequence - sel->sequence) > 0)) /* newer (wrap-safe) */
        {
            sel->sequence = scratch->sequence;
            sel->newest = i;
            sel->found = true;
        }
    }

    sel->next = (sel->found == true) ? (uint8_t)(1u - sel->newest) : 0u; /* the other slot, or slot 0 */
}

/**
 * @brief Validate and write candidate BmsConfig into the alternate NVOCMP slot with read-back.
 *
 * @param[in] c  Validated staged configuration record ready for persistence.
 *
 * @return true if NV write + read-back verification matched; false otherwise (live slot untouched).
 */
static bool Cfg_SaveWithCustom(const BmsConfig *c, uint16_t packGain, const uint16_t *customMv, uint8_t customValid)
{
    Cfg_Selection sel; /* where to write                              */
    Cfg_Slot scratch;  /* transient NV record buffer (kept off .bss)  */
    uint32_t sequence; /* generation written                          */
    uint16_t crc;      /* CRC written                                 */

    /* Scan slots A/B to locate newest generation and safe inactive alternate destination. */
    Cfg_Select(&sel, &scratch);

    if (sel.readError == true)
    {
        return false; /* never overwrite what could not be read */
    }

    /* Increment generation sequence, populate version/length header, and append CRC16. */
    sequence = (sel.found == true) ? (sel.sequence + 1u) : 1u; /* one newer than the newest valid */
    (void)memset(&scratch, 0, sizeof(scratch));                /* padding = 0                     */
    scratch.version = CFG_SLOT_VERSION;
    scratch.length = (uint16_t)sizeof(BmsConfig);
    scratch.sequence = sequence;
    scratch.values = *c;
    scratch.packGain = packGain;
    if ((customValid == 1u) && (customMv != NULL))
    {
        (void)memcpy(scratch.customOcvMv, customMv, sizeof(scratch.customOcvMv));
        scratch.customOcvValid = 1u;
    }
    scratch.crc = Cfg_SlotCrc(&scratch); /* last */
    crc = scratch.crc;                   /* kept for the read-back check */

    /* Write inactive alternate slot so power loss during programming preserves existing live slot. */
    if (osal_snv_write((osalSnvId_t)(CFG_SLOT_FIRST + sel.next), (osalSnvLen_t)sizeof(scratch), &scratch) !=
        SUCCESS) /* never over the newest valid slot: it survives a failed write */
    {
        return false;
    }

    /* Read back: intact, this sequence, these values. */
    (void)memset(&scratch, 0, sizeof(scratch));

    if ((osal_snv_read((osalSnvId_t)(CFG_SLOT_FIRST + sel.next), (osalSnvLen_t)sizeof(scratch), &scratch) != SUCCESS) ||
        (Cfg_SlotOk(&scratch) == false) || (scratch.sequence != sequence) || (scratch.crc != crc) ||
        (memcmp(&scratch.values, c, sizeof(*c)) != 0) || (scratch.customOcvValid != customValid) ||
        ((customValid == 1u) && (memcmp(scratch.customOcvMv, customMv, sizeof(scratch.customOcvMv)) != 0)))
    {
        return false;
    }

    cfg_sequence = sequence; /* reported in the 0x18 summary */

    return true;
}

static bool Cfg_Save(const BmsConfig *c, uint16_t packGain)
{
    return Cfg_SaveWithCustom(c, packGain, cfg_customOcvMv, cfg_customOcvValid);
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Load active BmsConfig from newest valid NVOCMP slot at boot (or load defaults).
 *
 * @return BMS_THRESHOLDS_FROM_NVM if loaded cleanly from flash, else BMS_THRESHOLDS_FROM_DEFAULTS.
 */
BmsThresholds_Source BmsConfig_Load(void)
{
    Cfg_Selection sel; /* newest valid slot                  */
    Cfg_Slot scratch;  /* transient NV buffer (off .bss)     */

    cfg_state = BMS_CFG_IDLE; /* nothing staged after a restart */
    cfg_result = BMS_CFG_R_NONE;
    Cfg_Select(&sel, &scratch);

    if ((sel.found == true) && (Cfg_ReadMigrated(sel.newest, &scratch) == SUCCESS) &&
        (Cfg_SlotOk(&scratch) == true)) /* re-read the newest slot and apply it */
    {
        cfg_live = scratch.values;
        cfg_packGain = scratch.packGain;
        cfg_customOcvValid = scratch.customOcvValid;
        if (cfg_customOcvValid == 1u)
        {
            (void)memcpy(cfg_customOcvMv, scratch.customOcvMv, sizeof(cfg_customOcvMv));
        }
        else
        {
            (void)memset(cfg_customOcvMv, 0, sizeof(cfg_customOcvMv));
        }
        cfg_sequence = scratch.sequence;
        cfg_source = (uint8_t)BMS_THRESHOLDS_FROM_NVM;
    }
    else /* blank or damaged store: defaults (nothing written until a confirmed change) */
    {
        BmsConfig_Defaults(&cfg_live);
        cfg_packGain = 0u;
        cfg_customOcvValid = 0u;
        (void)memset(cfg_customOcvMv, 0, sizeof(cfg_customOcvMv));
        cfg_sequence = 0u;
        cfg_source = (uint8_t)BMS_THRESHOLDS_FROM_DEFAULTS;
    }

    return (BmsThresholds_Source)cfg_source;
}

/**
 * @brief Return read-only pointer to currently active committed BmsConfig record.
 *
 * @return Pointer to @c cfg_live (thresholds, pack parameters, BLE name, limits).
 */
const BmsConfig *BmsConfig_Live(void)
{
    return &cfg_live;
}

const char *BmsConfig_Password(void)
{
    return (cfg_live.password[0] != '\0') ? cfg_live.password : BMS_CFG_PASSWORD_DEFAULT;
}

/**
 * @brief Select staged edit copy (if active) or live record for command 0x18 readback.
 *
 * @param[in] staged  true to inspect uncommitted staged edits while session is non-IDLE.
 *
 * @return Pointer to staged or live BmsConfig structure.
 */
const BmsConfig *BmsConfig_View(bool staged)
{
    return ((staged == true) && (cfg_state != BMS_CFG_IDLE)) ? &cfg_staged : &cfg_live;
}

/**
 * @brief Write one staged field over BLE command 0x19 into cfg_staged after type/range checks.
 *
 * @param[in] field  BmsConfig_Field enum ID (0..27).
 * @param[in] index  Element index (numbers) or byte offset (strings).
 * @param[in] data   Raw little-endian payload bytes from BLE write attribute.
 * @param[in] len    Payload byte length (1..16).
 * @param[in] nowMs  Current millisecond timestamp to restart idle edit timeout.
 *
 * @return BMS_CFG_OK on accept, or corresponding BMS_CFG_ERR_* ACK code.
 */
BmsConfig_Answer BmsConfig_Write(uint8_t field, uint8_t index, const uint8_t *data, uint8_t len, uint32_t nowMs)
{
    const Cfg_FieldInfo *f; /* field's table row                 */
    uint8_t *at;            /* field's first byte in the staged copy */
    uint8_t size;           /* bytes per element                 */

    bool clearPassword;

    if (field >= (uint8_t)BMS_CFG_FIELD_COUNT) /* no such field */
    {
        return BMS_CFG_ERR_ID;
    }

    f = &cfg_fields[field];

    if ((f->flags & CFG_ROFF) != 0u) /* shunt calibration: not writable in this build */
    {
        return BMS_CFG_ERR_DISABLED;
    }

    if (cfg_state == BMS_CFG_AWAITING)
    {
        return BMS_CFG_ERR_STATE; /* discard first: what was submitted is what gets confirmed */
    }

    clearPassword = (field == (uint8_t)BMS_CFG_F_PASSWORD) && (index == 0u) && (len == 0u);
    if (((clearPassword == false) && ((data == NULL) || (len == 0u))) ||
        (len > BMS_CFG_WRITE_MAX)) /* 1..16 bytes; 0 clears password */
    {
        return BMS_CFG_ERR_LENGTH;
    }

    at = (uint8_t *)&cfg_staged + f->offset;

    if (f->kind == (uint8_t)CFG_STR) /* text, possibly in several chunks */
    {
        /* index = byte offset; offset 0 starts the text afresh; the
         * terminator always stays inside the field. */
        if (((uint32_t)index + len) > (uint32_t)(f->count - 1u)) /* would overwrite the terminator */
        {
            return BMS_CFG_ERR_LENGTH;
        }

        Cfg_StartEdit(nowMs);

        if (index == 0u) /* first chunk: clear the old text */
        {
            (void)memset(at, 0, f->count);
        }

        if (len > 0u)
        {
            (void)memcpy(at + index, data, len); /* printable check at submit */
        }

        return BMS_CFG_OK;
    }

    size = Cfg_Size(f->kind);

    if ((len != size) || (index >= f->count)) /* exactly one element, inside the array */
    {
        return (index >= f->count) ? BMS_CFG_ERR_ID : BMS_CFG_ERR_LENGTH;
    }

    /* Keep existing zero-count records readable, but require 1..6 on new BLE writes. */
    if (((field == BMS_CFG_F_NTC_MASK) && (data[0] == 0u)) || (Cfg_InRange(f, Cfg_UnpackRaw(data, size)) == false))
    {
        return BMS_CFG_ERR_RANGE;
    }

    Cfg_StartEdit(nowMs);
    (void)memcpy(at + (index * size), data, size); /* byte copy: no alignment assumption */

    return BMS_CFG_OK;
}

BmsConfig_Answer BmsConfig_StagePackGain(uint16_t gain, uint32_t nowMs)
{
    if (cfg_state == BMS_CFG_AWAITING)
    {
        return BMS_CFG_ERR_STATE;
    }

    Cfg_StartEdit(nowMs);
    cfg_stagedPackGain = gain;
    if (gain != 0u)
    {
        cfg_staged.packOffsetMv = 0; /* the new gain already contains the old trim */
    }

    return BMS_CFG_OK;
}

uint16_t BmsConfig_PackGain(bool staged)
{
    return ((staged == true) && (cfg_state != BMS_CFG_IDLE)) ? cfg_stagedPackGain : cfg_packGain;
}

#if (BMS_CFG_SHUNT_CAL_ENABLE == 1)
/**
 * @brief Derive effective shunt from the last meter/BMS current pair before validating submit.
 *
 * Skips recalculation when shuntUohmX10 was edited explicitly in the same submit, or when the
 * calibration pair did not change from the live record. Result outside 0..65535 becomes 0.
 * The new shunt ends a multi-point table, so what the table had corrected is taken out first.
 */
static void Cfg_ApplyCurrentCalibration(BmsConfig *c)
{
    uint64_t shunt;
    int32_t afeMa;

    if ((c->shuntUohmX10 != cfg_live.shuntUohmX10) ||
        ((c->currentCalClampMa == cfg_live.currentCalClampMa) && (c->currentCalAfeMa == cfg_live.currentCalAfeMa)) ||
        (c->currentCalClampMa <= 0) || (c->currentCalAfeMa <= 0))
    {
        return;
    }

    afeMa = c->currentCalAfeMa;
    if ((BmsCurrentCal_Count(cfg_live.shuntUohmX10) != 0u) && (afeMa <= 320000))
    {
        /* The pair has no sign: the mean of the charge and the discharge side. */
        int16_t at = (int16_t)(afeMa / 10);
        afeMa = 5 * ((int32_t)BmsCurrentCal_Raw(at, cfg_live.shuntUohmX10) -
                     BmsCurrentCal_Raw((int16_t)-at, cfg_live.shuntUohmX10));
    }

    shunt = (((uint64_t)cfg_live.shuntUohmX10 * (uint32_t)afeMa) + ((uint32_t)c->currentCalClampMa / 2u)) /
            (uint32_t)c->currentCalClampMa;
    c->shuntUohmX10 = (shunt > 0xFFFFu) ? 0u : (uint16_t)shunt;
}
#endif

/**
 * @brief Freeze staged copy and start the 12 s window for Configuration confirmation (cmd 0x1A 1, Standby only).
 *
 * @param[in] t      Live protection thresholds for cross-validation (storageMv > cuvTripMv).
 * @param[in] nowMs  Current millisecond timestamp starting the 12 s expiry clock.
 *
 * @return BMS_CFG_OK if AWAITING started, BMS_CFG_ERR_STATE/RANGE if rejected.
 */
BmsConfig_Answer BmsConfig_Submit(const BmsThresholds *t, uint32_t nowMs)
{
    uint16_t stagedShunt = cfg_staged.shuntUohmX10;

    if (cfg_state != BMS_CFG_EDITING) /* nothing staged, or already submitted */
    {
        return BMS_CFG_ERR_STATE;
    }

#if (BMS_CFG_SHUNT_CAL_ENABLE == 1)
    Cfg_ApplyCurrentCalibration(&cfg_staged); /* new meter/BMS pair: fold it into the shunt */
#endif

    if (BmsConfig_Valid(&cfg_staged, t) == false) /* whole record, cross-field rules included */
    {
        cfg_staged.shuntUohmX10 = stagedShunt;
        cfg_result = BMS_CFG_R_INVALID;

        return BMS_CFG_ERR_RANGE; /* stays EDITING: fix the field and submit again */
    }

    cfg_state = BMS_CFG_AWAITING; /* now frozen: further writes refused */
    cfg_since = nowMs;            /* confirmation/commit window starts */

    return BMS_CFG_OK;
}

/**
 * @brief Cancel staged configuration session (command 0x1A 0) while leaving cfg_live untouched.
 */
void BmsConfig_Discard(void)
{
    if (cfg_state != BMS_CFG_IDLE)
    {
        cfg_state = BMS_CFG_IDLE;
        cfg_result = BMS_CFG_R_DISCARDED;
    }
}

/**
 * @brief Step config confirmation state machine (100 ms BLE task): idle timeout, link drop, save.
 *
 * @param[in] nowMs          Current millisecond uptime.
 * @param[in] confirmWindow  True while the state chart is in Configuration confirmation (state 5),
 *                           entered from Standby only (bms_telemetry.c reads it from the reading snapshot).
 * @param[in] connected      True while BLE link remains open (link drop cancels AWAITING).
 *
 * @return true only when a submitted configuration was persisted, verified, and made live.
 */
bool BmsConfig_Step(uint32_t nowMs, bool confirmWindow, bool connected)
{
    switch (cfg_state)
    {
        case BMS_CFG_EDITING:                                                /* writes coming in */
            if (Cfg_Reached(nowMs, cfg_since, BMS_CFG_EDIT_IDLE_MS) == true) /* 60 s without a write */
            {
                cfg_state = BMS_CFG_IDLE;
                cfg_result = BMS_CFG_R_DISCARDED;
            }

            return false;

        case BMS_CFG_AWAITING: /* submitted: saved only in Configuration confirmation */
            /* As the state chart: a confirmation needs the link that asked for it. */
            if (connected == false)
            {
                cfg_state = BMS_CFG_IDLE;
                cfg_result = BMS_CFG_R_DISCARDED;

                return false;
            }

            if (confirmWindow == true) /* the chart is in Configuration confirmation */
            {
                cfg_state = BMS_CFG_IDLE;

                if (Cfg_Save(&cfg_staged, cfg_stagedPackGain) ==
                    false) /* not stored: the live record stays as it was */
                {
                    cfg_result = BMS_CFG_R_SAVE_FAILED;

                    return false;
                }

                cfg_packGain = cfg_stagedPackGain;
                cfg_live = cfg_staged; /* applied only once stored and verified */
                cfg_source = (uint8_t)BMS_THRESHOLDS_FROM_NVM;
                cfg_result = BMS_CFG_R_CONFIRMED;

                return true; /* the caller re-applies the name */
            }

            if (Cfg_Reached(nowMs, cfg_since, BMS_CFG_CONFIRM_MS) == true) /* never confirmed (left Standby) */
            {
                cfg_state = BMS_CFG_IDLE;
                cfg_result = BMS_CFG_R_EXPIRED;
            }

            return false;

        case BMS_CFG_IDLE: /* nothing staged */
        default:
            return false;
    }
}

/**
 * @brief Return true while a submitted configuration waits for Configuration confirmation.
 */
bool BmsConfig_Awaiting(void)
{
    return (cfg_state == BMS_CFG_AWAITING);
}

/**
 * @brief Copy live NV sequence, CRC16, state, last result, and remaining confirm seconds for 0x18 ACK.
 *
 * @param[out] out    Destination BmsConfig_Status struct (passed from bms_telemetry.c).
 * @param[in]  nowMs  Current millisecond uptime to calculate secondsLeft countdown.
 */
void BmsConfig_GetStatus(BmsConfig_Status *out, uint32_t nowMs)
{
    uint32_t elapsed;

    if (out == NULL)
    {
        return;
    }

    out->sequence = cfg_sequence;                     /* 0x18 ACK [8..11]  */
    out->crc = BmsCrc16(&cfg_live, sizeof(cfg_live)); /* [12..13]          */
    out->state = (uint8_t)cfg_state;                  /* [4]               */
    out->result = (uint8_t)cfg_result;                /* [5]               */
    out->source = cfg_source;                         /* [6]               */
    out->secondsLeft = 0u;                            /* [7]               */

    if (cfg_state == BMS_CFG_AWAITING) /* countdown for the app, rounded up */
    {
        elapsed = nowMs - cfg_since;
        out->secondsLeft =
            (elapsed >= BMS_CFG_CONFIRM_MS) ? 0u : (uint8_t)((BMS_CFG_CONFIRM_MS - elapsed + 999u) / 1000u);
    }
}

bool BmsConfig_GetCustomOcv(uint16_t outMv[BMS_CFG_CUSTOM_OCV_POINTS])
{
    if ((cfg_customOcvValid == 0u) || (outMv == NULL))
    {
        return false;
    }

    (void)memcpy(outMv, cfg_customOcvMv, sizeof(cfg_customOcvMv));
    return true;
}

BmsConfig_Answer BmsConfig_SaveCustomOcv(const uint16_t inMv[BMS_CFG_CUSTOM_OCV_POINTS])
{
    if (cfg_state == BMS_CFG_AWAITING)
    {
        return BMS_CFG_ERR_STATE;
    }

    if ((inMv == NULL) || (Cfg_CustomOcvValid(inMv) == false))
    {
        return BMS_CFG_ERR_RANGE;
    }

    if (Cfg_SaveWithCustom(&cfg_live, cfg_packGain, inMv, 1u) == false)
    {
        return BMS_CFG_ERR_NVM;
    }

    (void)memcpy(cfg_customOcvMv, inMv, sizeof(cfg_customOcvMv));
    cfg_customOcvValid = 1u;
    cfg_source = (uint8_t)BMS_THRESHOLDS_FROM_NVM;
    return BMS_CFG_OK;
}
