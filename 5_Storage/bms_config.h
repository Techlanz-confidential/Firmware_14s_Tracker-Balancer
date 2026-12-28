/**
 * @file  bms_config.h
 * @brief Device configuration record (port of the old BSW/CONFIG BmsConfig).
 *
 * BLE task only (osal_snv). Every field of the old record is here except the
 * protection limits, which live in the thresholds record (bms_thresholds.h)
 * because the AFE engine applies and verifies them; one copy only:
 *   old ovTripMv/ovClearMv/uvTripMv/uvClearMv  -> covTripMv/covClearMv/cuvTripMv/cuvClearMv
 *   old fullChargeMv                           -> fullChargeMv
 *   old otTripC/otClearC/utTripC/utClearC      -> otTripDc/otClearDc/utTripDc/utClearDc (0.1 degC)
 *
 * Changes are two-phase: BLE writes go into a staged copy; a submit (only in
 * Standby, checked by bms_telemetry.c) validates the whole record; it is saved
 * only while the state chart is in Configuration confirmation (state 5), which
 * the chart enters from Standby only, within BMS_CFG_CONFIRM_MS while the
 * central stays connected. With BMS_CFG_REQUIRE_SW1_CONFIRM 0 the chart wrapper
 * confirms a pending change itself; with 1 a 3 s SW1 hold is needed. An
 * unconfirmed submit or an idle edit expires and the live record is untouched.
 *
 * Stored in two alternating NV slots with a sequence number and CRC16; each
 * save is read back. A damaged or older-format record is ignored (defaults).
 *
 * Written now: everything except the shunt/current calibration fields when
 * BMS_CFG_SHUNT_CAL_ENABLE is 0. Password (field 15) is writable, never read
 * back in 0xAE frames, and gates threshold reset-to-defaults (0x12). Used now:
 * the device name (GAP name and scan response), automatic storage delay,
 * storage target, and minimum bleed voltage.
 */
#ifndef BMS_CONFIG_H
#define BMS_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "1_Init/bms_build_config.h"
#include "bms_thresholds.h"
#include "6_SOC_Indicator/bms_features.h"

#ifdef __cplusplus
extern "C"
{
#endif

#ifndef BMS_CFG_SHUNT_CAL_ENABLE
#define BMS_CFG_SHUNT_CAL_ENABLE BMS_CURRENT_SENSING /* 1: current build only; 0: disabled in voltage build */
#endif

#ifndef BMS_CFG_REQUIRE_SW1_CONFIRM
#define BMS_CFG_REQUIRE_SW1_CONFIRM (1) /* 0: chart confirms in Standby itself; 1: needs a 3 s SW1 hold */
#endif

#define BMS_CFG_VERSION          (6u)
#define BMS_CFG_CELLS            (14u)           /* Wire array size kept at 14 for 172 B BmsConfig compatibility. */
#define BMS_CFG_DEFAULT_CELLS    BMS_BOARD_CELLS /* the cells of this board (bms_board.h) */
#define BMS_CFG_NTCS             (6u)
#define BMS_CFG_CHEMISTRY_LEN    (11u) /* buffers include the terminator */
#define BMS_CFG_NAME_LEN         (21u)
#define BMS_CFG_BATTERY_ID_LEN   (14u)
#define BMS_CFG_PASSWORD_LEN     (11u)
#define BMS_CFG_PASSWORD_DEFAULT "12345" /* 0x12 password while none of its own is stored */
#define BMS_CFG_NAME_PREFIX      "Vouwl"
#define BMS_CFG_CONFIRM_MS       (12000u)
#define BMS_CFG_CONFIRM_HOLD_S   (3u)
#define BMS_CFG_EDIT_IDLE_MS     (60000u)
#define BMS_CFG_WRITE_MAX        (16u) /* data bytes in one field write */

/* Field 23 stores the number of fitted sensors in connector order. Only telemetry
 * and the protection engine use a bit mask. A legacy count of zero stays off. */
static inline uint8_t BmsConfig_NtcMask(uint8_t count)
{
    return (uint8_t)((1u << ((count > BMS_CFG_NTCS) ? BMS_CFG_NTCS : count)) - 1u);
}

/** The record, little endian, natural alignment, no padding (asserted). */
typedef struct
{
    uint32_t maxChargeCurrentMa; /**< Informational: no shunt here.      */
    /* Informational discharge current limit in milliamperes on the voltage-only board. */
    uint32_t maxDischargeCurrentMa;
    uint32_t autoStorageMinutes; /**< 0 disables.                        */
    int32_t currentCalClampMa;   /**< Meter reading (shunt calibration). */
    int32_t currentCalAfeMa;     /**< AFE reading at that point.         */
    /* Configured pack capacity in milliampere-hours. */
    uint16_t capacityMah;
    uint16_t balStartMv; /**< Spread threshold for ordinary levelling (inactive).  */
    /* Stored stop threshold for the cell voltage spread in millivolts. */
    uint16_t balStopMv;
    /* Stored balancing margin in millivolts. */
    uint16_t balMarginMv;
    /* Stored minimum cell voltage for balancing, in millivolts. */
    uint16_t balMinCellMv;
    /* Storage target per cell, in millivolts. */
    uint16_t storageMv;
    uint16_t lvl1LandingDv; /**< Pack, 0.1 V.                       */
    /* Second pack landing threshold, in tenths of a volt. */
    uint16_t lvl2LandingDv;
    int16_t cellOffsetMv[BMS_CFG_CELLS]; /**< Trim, +-10 mV.                     */
    int16_t packOffsetMv;                /**< Trim, +-10 mV.                     */
    uint16_t shuntUohmX10;               /**< 0.1 uOhm.                          */
    uint16_t ntcNominalR[BMS_CFG_NTCS];  /**< R25, ohm.                          */
    /* Configured cell internal resistance in milliohms. */
    uint16_t cellIrMilliOhm;
    /* One signed temperature trim in whole degrees Celsius per NTC input. */
    int8_t ntcOffsetC[BMS_CFG_NTCS];
    uint8_t ntcEnabledMask; /**< Field 23 stores a count, despite the legacy name. */
    /* Configured number of series cells. */
    uint8_t cellCount;
    /* Fixed-width, NUL-terminated pack chemistry label. */
    char chemistry[BMS_CFG_CHEMISTRY_LEN];
    /* NUL-terminated BLE name, including the required product prefix. */
    char deviceName[BMS_CFG_NAME_LEN];
    /* NUL-terminated pack identifier. */
    char batteryId[BMS_CFG_BATTERY_ID_LEN];
    char password[BMS_CFG_PASSWORD_LEN]; /**< Never sent over BLE.               */
    uint8_t activeStartMv;               /* v2 thresholds use three previously reserved bytes. */
    uint8_t activeStopMv;
    uint8_t passiveStopMv;
    uint16_t protRecoveryMs;  /* v3: BQ76952 0x92AF Protections:Recovery:Time (ms). */
    uint16_t otDelayMs;       /* v3: delay of an open or shorted thermistor (ms).    */
    uint16_t covWarnMv;       /* v4: Cell overvoltage warning threshold (mV).          */
    uint16_t cuvWarnMv;       /* v4: Cell undervoltage warning threshold (mV).         */
    int16_t otWarnDc;         /* v4: Overtemperature warning threshold (0.1 degC).     */
    int16_t utWarnDc;         /* v4: Undertemperature warning threshold (0.1 degC).    */
    uint16_t povWarn10mV;     /* v4: Pack overvoltage warning threshold (10 mV).       */
    uint16_t puvWarn10mV;     /* v4: Pack undervoltage warning threshold (10 mV).      */
    uint16_t warnDetectMs;    /* v5: BMS warning detection debounce time (ms).         */
    uint16_t warnRecoveryMs;  /* v5: BMS warning recovery debounce time (ms).          */
    uint8_t flightLogEnabled; /* v6 (field 38, offset 170): 0 = off (default), 1 = on. */
    uint8_t buildMode;        /* v6 (field 39, offset 171): always BMS_BUILD_MODE.     */
} BmsConfig;

/** Field ids for BLE writes (command 0x19) and the GUI. */
typedef enum
{
    BMS_CFG_F_CHEMISTRY = 0,
    BMS_CFG_F_CELL_COUNT,
    BMS_CFG_F_CAPACITY,
    BMS_CFG_F_MAX_CHARGE,
    BMS_CFG_F_MAX_DISCHARGE,
    BMS_CFG_F_BAL_START,
    BMS_CFG_F_BAL_STOP,
    BMS_CFG_F_BAL_MARGIN,
    BMS_CFG_F_BAL_MIN_CELL,
    BMS_CFG_F_STORAGE,
    BMS_CFG_F_AUTO_STORAGE,
    BMS_CFG_F_LVL1,
    BMS_CFG_F_LVL2,
    BMS_CFG_F_NAME,
    BMS_CFG_F_BATTERY_ID,
    BMS_CFG_F_PASSWORD,
    BMS_CFG_F_CELL_OFFSET,
    BMS_CFG_F_PACK_OFFSET,
    BMS_CFG_F_SHUNT,
    BMS_CFG_F_CAL_CLAMP,
    BMS_CFG_F_CAL_AFE,
    BMS_CFG_F_NTC_R25,
    BMS_CFG_F_NTC_OFFSET,
    BMS_CFG_F_NTC_MASK,
    BMS_CFG_F_CELL_IR,
    BMS_CFG_F_ACTIVE_START,
    BMS_CFG_F_ACTIVE_STOP,
    BMS_CFG_F_PASSIVE_STOP,
    BMS_CFG_F_PROT_RECOVERY,
    BMS_CFG_F_OT_DELAY,
    BMS_CFG_F_COV_WARN,
    BMS_CFG_F_CUV_WARN,
    BMS_CFG_F_OT_WARN,
    BMS_CFG_F_UT_WARN,
    BMS_CFG_F_POV_WARN,
    BMS_CFG_F_PUV_WARN,
    BMS_CFG_F_WARN_DETECT,
    BMS_CFG_F_WARN_RECOVERY,
    BMS_CFG_F_FLIGHT_LOG_ENABLED, /* 38 (0x26): 0 = off, 1 = on            */
    BMS_CFG_F_BUILD_MODE,         /* 39 (0x27): 1 = voltage, 2 = current   */
    BMS_CFG_FIELD_COUNT
} BmsConfig_Field;

typedef enum
{
    BMS_CFG_IDLE = 0,    /**< No staged change.                                */
    BMS_CFG_EDITING = 1, /**< Writes going into the staged copy.               */
    BMS_CFG_AWAITING = 2 /**< Submitted and valid: waiting for the SW1 hold.   */
} BmsConfig_State;

typedef enum
{
    BMS_CFG_R_NONE = 0,
    BMS_CFG_R_CONFIRMED = 1,   /**< Applied and stored.                           */
    BMS_CFG_R_EXPIRED = 2,     /**< No SW1 hold in time: nothing changed.         */
    BMS_CFG_R_DISCARDED = 3,   /**< Discarded (command or idle edit).             */
    BMS_CFG_R_SAVE_FAILED = 4, /**< NV write failed: live record unchanged.       */
    BMS_CFG_R_INVALID = 5      /**< Submit refused: the record does not validate. */
} BmsConfig_Result;

/** Write/submit answers; numerically the telemetry ACK result codes. */
typedef enum
{
    BMS_CFG_OK = 0,
    BMS_CFG_ERR_LENGTH = 1,
    BMS_CFG_ERR_ID = 2,
    BMS_CFG_ERR_RANGE = 3,
    BMS_CFG_ERR_NVM = 4,      /**< Custom curve persistence failed.              */
    BMS_CFG_ERR_DISABLED = 6, /**< Field cannot be written in this build.        */
    BMS_CFG_ERR_STATE = 7     /**< Not now (waiting for confirmation, or idle).  */
} BmsConfig_Answer;

typedef struct
{
    uint32_t sequence;   /**< NV generation of the live record (0 = defaults). */
    uint16_t crc;        /**< CRC16 of the live record.                        */
    uint8_t state;       /**< BmsConfig_State.                                 */
    uint8_t result;      /**< BmsConfig_Result of the last staged change.      */
    uint8_t source;      /**< BmsThresholds_Source numbering.                  */
    uint8_t secondsLeft; /**< To confirm, while AWAITING.                      */
} BmsConfig_Status;

/** @brief BLE task, once at start. @return where the record came from. */
BmsThresholds_Source BmsConfig_Load(void);

/* Fill caller storage with factory defaults without committing them. */
void BmsConfig_Defaults(BmsConfig *out);

/** @brief Whole-record check; @p t (may be NULL) for the cross-checks against the thresholds. */
bool BmsConfig_Valid(const BmsConfig *c, const BmsThresholds *t);

/** @brief The live record (read only). */
const BmsConfig *BmsConfig_Live(void);

/** @brief The password 0x12 asks for: the stored one, or BMS_CFG_PASSWORD_DEFAULT if none is. */
const char *BmsConfig_Password(void);

/** @brief Live, or the staged copy while editing/awaiting. */
const BmsConfig *BmsConfig_View(bool staged);

/** @brief Field write into the staged copy (starts editing). */
BmsConfig_Answer BmsConfig_Write(uint8_t field, uint8_t index, const uint8_t *data, uint8_t len, uint32_t nowMs);

/**
 * @brief Stage the AFE Pack Gain (0 = factory trim); saved by the same submit and confirmation.
 *
 * Stored beside the record, not in it: the 172 bytes of 0x18 do not change.
 */
BmsConfig_Answer BmsConfig_StagePackGain(uint16_t gain, uint32_t nowMs);

/** @brief Pack Gain in use, or the staged one while editing/awaiting. */
uint16_t BmsConfig_PackGain(bool staged);

/** @brief Submit (validate, then wait for Configuration confirmation) the staged copy. */
BmsConfig_Answer BmsConfig_Submit(const BmsThresholds *t, uint32_t nowMs);
/* End the edit session without committing staged fields. */
void BmsConfig_Discard(void);

/**
 * @brief BLE task, periodically: save in Configuration confirmation, expiry.
 *        A submitted change is dropped if the central disconnects (as the
 *        state chart) or is not confirmed within BMS_CFG_CONFIRM_MS.
 * @param confirmWindow  True while the state chart is in Configuration confirmation (5).
 * @return true when a new record has just been applied (re-read consumers).
 */
bool BmsConfig_Step(uint32_t nowMs, bool confirmWindow, bool connected);

/** @brief True while a submitted change waits for Configuration confirmation (state chart input). */
bool BmsConfig_Awaiting(void);

/* Snapshot the live generation, CRC and remaining confirmation window for the GUI. */
void BmsConfig_GetStatus(BmsConfig_Status *out, uint32_t nowMs);

/** Number of custom OCV curve points stored alongside configuration in NVM. */
#define BMS_CFG_CUSTOM_OCV_POINTS (21u)

/** @brief Read saved 21-point custom OCV curve (mV); returns false if none stored. */
bool BmsConfig_GetCustomOcv(uint16_t outMv[BMS_CFG_CUSTOM_OCV_POINTS]);

/** @brief Validate and save a 21-point custom OCV curve to alternating NV slot. */
BmsConfig_Answer BmsConfig_SaveCustomOcv(const uint16_t inMv[BMS_CFG_CUSTOM_OCV_POINTS]);

#ifdef __cplusplus
}
#endif

#endif /* BMS_CONFIG_H */
