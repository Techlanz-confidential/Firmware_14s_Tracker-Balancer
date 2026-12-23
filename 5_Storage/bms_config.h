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
 * Written now: everything including password (field 15, never read back
 * in 0xAE frames, gates threshold reset-to-defaults 0x12); the shunt/current
 * calibration fields only when BMS_CFG_SHUNT_CAL_ENABLE is 1. Used now: the
 * device name (GAP name and scan response), automatic storage delay, storage
 * target, minimum bleed voltage, and the effective shunt (AFE CC Gain and the
 * OCC/OCD1/OCD2 thresholds).
 *
 * Current calibration (one point): with a steady current flowing, the GUI
 * stages currentCalClampMa (clamp meter, mA) and currentCalAfeMa (what the
 * BMS reported at that moment, mA, both as magnitudes) and submits. When the
 * pair differs from the live pair and shuntUohmX10 was not edited in the same
 * submit, BmsConfig_Submit() folds it into the shunt:
 *     shuntUohmX10 = live shuntUohmX10 x currentCalAfeMa / currentCalClampMa
 * (the AFE reads V / R_used; the meter reads V / R_true). The pair stays in
 * the record as the last calibration; the ratio must lie within 0.25..4 and
 * the result within 10 uOhm..1 mOhm, or the submit is refused.
 */
#ifndef BMS_CONFIG_H
#define BMS_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bms_thresholds.h"

#ifdef __cplusplus
extern "C"
{
#endif

#ifndef BMS_CFG_SHUNT_CAL_ENABLE
#define BMS_CFG_SHUNT_CAL_ENABLE (1) /* 1: shunt/current calibration writable over BLE; 0: read-only */
#endif

/** Default effective shunt, 0.1 uOhm: must equal BMS_AFE_SHUNT_UOHM x 10 (asserted in bms_telemetry.c). */
#define BMS_CFG_SHUNT_DEFAULT_X10 (1100u)

#ifndef BMS_CFG_REQUIRE_SW1_CONFIRM
#define BMS_CFG_REQUIRE_SW1_CONFIRM (1) /* 0: chart confirms in Standby itself; 1: needs a 3 s SW1 hold */
#endif

#define BMS_CFG_VERSION        (5u) /* v5: BMS warning thresholds & debounce timers */
#define BMS_CFG_CELLS          (14u)
#define BMS_CFG_NTCS           (6u)
#define BMS_CFG_CHEMISTRY_LEN  (11u) /* buffers include the terminator */
#define BMS_CFG_NAME_LEN       (21u)
#define BMS_CFG_BATTERY_ID_LEN (14u)
#define BMS_CFG_PASSWORD_LEN   (11u)
#define BMS_CFG_NAME_PREFIX    "Vouwl"
#define BMS_CFG_CONFIRM_MS     (12000u)
#define BMS_CFG_CONFIRM_HOLD_S (3u)
#define BMS_CFG_EDIT_IDLE_MS   (60000u)
#define BMS_CFG_WRITE_MAX      (16u) /* data bytes in one field write */

/** The record, little endian, natural alignment, no padding (asserted). */
typedef struct
{
    uint32_t maxChargeCurrentMa; /**< Charge current limit (mA).         */
    /* Informational discharge current limit in milliamperes on the voltage-only board. */
    uint32_t maxDischargeCurrentMa;
    uint32_t autoStorageMinutes; /**< 0 disables.                        */
    int32_t currentCalClampMa;   /**< Meter reading (shunt calibration). */
    int32_t currentCalAfeMa;     /**< BMS reading at that point (mA).    */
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
    uint16_t shuntUohmX10;               /**< Effective shunt, 0.1 uOhm.         */
    uint16_t ntcNominalR[BMS_CFG_NTCS];  /**< R25, ohm.                          */
    /* Configured cell internal resistance in milliohms. */
    uint16_t cellIrMilliOhm;
    /* One signed temperature trim in whole degrees Celsius per NTC input. */
    int8_t ntcOffsetC[BMS_CFG_NTCS];
    uint8_t ntcEnabledMask; /**< Bit n: NTC n fitted.               */
    /* Configured number of series cells. */
    uint8_t cellCount;
    /* Fixed-width, NUL-terminated pack chemistry label. */
    char chemistry[BMS_CFG_CHEMISTRY_LEN];
    /* NUL-terminated BLE name, including the required product prefix. */
    char deviceName[BMS_CFG_NAME_LEN];
    /* NUL-terminated pack identifier. */
    char batteryId[BMS_CFG_BATTERY_ID_LEN];
    char password[BMS_CFG_PASSWORD_LEN]; /**< Never sent over BLE.               */
    uint8_t activeStartMv;  /* v2 thresholds use three previously reserved bytes. */
    uint8_t activeStopMv;
    uint8_t passiveStopMv;
    uint16_t protRecoveryMs; /* v3: BQ76952 0x92AF Protections:Recovery:Time (ms). */
    uint16_t otDelayMs;      /* v3: BQ76952 0x929B Protections:OTC:Delay (ms).      */
    uint16_t covWarnMv;      /* v5: Cell overvoltage warning threshold (mV).          */
    uint16_t cuvWarnMv;      /* v5: Cell undervoltage warning threshold (mV).         */
    int16_t  otWarnDc;       /* v5: Overtemperature warning threshold (0.1 degC).     */
    int16_t  utWarnDc;       /* v5: Undertemperature warning threshold (0.1 degC).    */
    uint16_t povWarn10mV;    /* v5: Pack overvoltage warning threshold (10 mV).       */
    uint16_t puvWarn10mV;    /* v5: Pack undervoltage warning threshold (10 mV).      */
    uint16_t warnDetectMs;   /* v5: BMS warning detection debounce time (ms).         */
    uint16_t warnRecoveryMs; /* v5: BMS warning recovery debounce time (ms).          */
    uint8_t reserved[2];     /**< Zero.                                           */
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

/** @brief Live, or the staged copy while editing/awaiting. */
const BmsConfig *BmsConfig_View(bool staged);

/** @brief Field write into the staged copy (starts editing). */
BmsConfig_Answer BmsConfig_Write(uint8_t field, uint8_t index, const uint8_t *data, uint8_t len, uint32_t nowMs);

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
