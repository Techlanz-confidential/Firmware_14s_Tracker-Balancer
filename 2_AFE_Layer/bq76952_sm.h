/**
 * @file  bq76952_sm.h
 * @brief Non-blocking BQ76952 engine: one I2C transaction at a time, stepped
 *        from one software interrupt (bms_core.c), never waiting in a loop.
 *
 * Contexts:
 *  - BmsAfe_Step(): the BMS software interrupt only (bms_core.c).
 *  - BmsAfe_I2cCallback(): TI I2C driver callback (its SWI); records and wakes.
 *  - BmsAfe_Open()/BmsAfe_Recover()/BmsAfe_RequestConfig()/BmsAfe_RequestReg2():
 *    BLE task only.
 *
 * Never sent: the AFE RESET subcommand, FET commands, shutdown commands, any
 * write to REG0 Config or REG12 Config (data memory). On the tracker PCB the
 * MCU runs from REG1, so any of those could cut its own supply. Auto-shutdown
 * is written off for the same reason.
 *
 * REG2 is the one supply the firmware switches, live, with REG12_CONTROL
 * (subcommand 0x0098, RAM only; an AFE reset returns to the power-up setting).
 * Every byte sent is REG1's power-up nibble exactly as read (it must be 0x0D:
 * REG1 on at 3.3 V) with REG2 at 3.3 V, on (0xDD) or off (0xCD). It is sent
 * only when the power-up setting shows REG2 off, or on at 3.3 V, so REG2's
 * voltage is never changed while REG2 is on (TRM SLUUBY2B 6.3.2), whatever the
 * AFE's live state is after an MCU reset. Refused when SEALED (REG12 Config
 * cannot be read), in CONFIG_UPDATE or with an AFE reset not yet handled.
 */
#ifndef BQ76952_SM_H
#define BQ76952_SM_H

#include <stdbool.h>
#include <stdint.h>

#include <ti/drivers/I2C.h>

#include "5_Storage/bms_thresholds.h"
#include "4_Models/bms/bms_models.h"
#include "bms_faults.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BMS_AFE_CHANNELS (16u)

/** Engine state, sent in telemetry. */
typedef enum
{
    BMS_AFE_ST_IDLE = 0,    /**< Not opened.                                       */
    BMS_AFE_ST_PROBE = 1,   /**< Reading the device number.                        */
    BMS_AFE_ST_CONFIG = 2,  /**< Writing thresholds inside CONFIG_UPDATE.           */
    BMS_AFE_ST_VERIFY = 3,  /**< Reading the written settings back.                 */
    BMS_AFE_ST_RUN = 4,     /**< Measuring every 100 ms.                            */
    BMS_AFE_ST_RECOVER = 5, /**< Waiting for the BLE task to reopen the I2C driver. */
    BMS_AFE_ST_BACKOFF = 6, /**< A failed step: retrying after a pause.             */
    BMS_AFE_ST_WAKE = 7,    /**< Volatile SLEEP_DISABLE command after initialization. */
    BMS_AFE_ST_REG2 = 8,    /**< Guarded REG12_CONTROL for a REG2 request.        */
    BMS_AFE_ST_OTP = 9      /**< Regulator OTP provisioning (provisioning images only). */
} BmsAfe_State;

/*
 * Regulator OTP provisioning image (docs/OTP_REGULATOR_PROVISIONING.md).
 *
 *   0 (default): normal firmware. No OTP code is compiled at all.
 *   1: TRIAL. Once per boot, writes REG0 Config 0x01 and REG12 Config 0xCD to
 *      the AFE's RAM, runs OTP_WR_CHECK, leaves CONFIG_UPDATE and switches REG1
 *      on live (REG12_CONTROL 0xCD). Nothing is burned.
 *   2: BURN. The same, then OTP_WRITE after OTP_WR_CHECK passes.
 *
 * Fixed targets, not configurable: REG0 on, REG1 3.3 V on, REG2 off (its
 * voltage code 3.3 V; the firmware switches REG2 on in RAM when J12 needs it).
 * Provisioning images never write thresholds or any other data memory, so
 * OTP_WRITE can only burn these two bytes. Nothing is written unless Battery
 * Status shows POR = 1 and not CONFIG_UPDATE (RAM is OTP + defaults), the AFE
 * is in FULLACCESS, the regulators are not already provisioned, and no enabled
 * output would be switched off or re-voltaged. OTP_WRITE only after
 * OTP_WR_CHECK returns 0x80. Every result goes out in telemetry frame 0xB2.
 */
#ifndef BMS_AFE_OTP_PROVISION
#define BMS_AFE_OTP_PROVISION (0)
#endif
#if (BMS_AFE_OTP_PROVISION != 0) && (BMS_AFE_OTP_PROVISION != 1) && (BMS_AFE_OTP_PROVISION != 2)
#error "BMS_AFE_OTP_PROVISION must be 0 (normal), 1 (trial) or 2 (burn)"
#endif

/** Regulator OTP provisioning result (frame 0xB2 [3]). */
typedef enum
{
    BMS_AFE_OTP_NOT_RUN = 0,          /**< Not attempted yet this boot.                         */
    BMS_AFE_OTP_RUNNING = 1,          /**< In progress.                                         */
    BMS_AFE_OTP_ALREADY_DONE = 2,     /**< REG0/REG12 already at target after a full reset.     */
    BMS_AFE_OTP_NEED_POWER_CYCLE = 3, /**< POR = 0 or CONFIG_UPDATE open: nothing written.      */
    BMS_AFE_OTP_NOT_FULLACCESS = 4,   /**< Not FULLACCESS (sealed/unsealed): nothing written.   */
    BMS_AFE_OTP_REGULATOR_HELD = 5,   /**< An enabled output differs from target: not touched.  */
    BMS_AFE_OTP_VERIFY_FAILED = 6,    /**< RAM read back differs: not burned.                   */
    BMS_AFE_OTP_CHECK_FAILED = 7,     /**< OTP_WR_CHECK not 0x80 (voltage, temp, OTP): not burned. */
    BMS_AFE_OTP_TRIAL_DONE = 8,       /**< Trial: RAM written, check passed, nothing burned.    */
    BMS_AFE_OTP_BURNED = 9,           /**< OTP_WRITE reported success.                          */
    BMS_AFE_OTP_WRITE_FAILED = 10,    /**< OTP_WRITE answered without success.                  */
    BMS_AFE_OTP_COMM_ERROR = 11       /**< An I2C step failed (result of OTP_WRITE unknown if sent). */
} BmsAfe_OtpOutcome;

/** Regulator OTP provisioning report (frame 0xB2). */
typedef struct
{
    uint8_t mode;           /**< BMS_AFE_OTP_PROVISION: 1 trial, 2 burn.              */
    uint8_t outcome;        /**< BmsAfe_OtpOutcome.                                    */
    uint16_t batteryStatus; /**< Battery Status before anything was written.           */
    uint8_t reg0Before;     /**< REG0 Config as found (OTP + defaults).                */
    uint8_t reg12Before;    /**< REG12 Config as found.                                */
    uint8_t reg0After;      /**< Read back after the RAM write.                        */
    uint8_t reg12After;
    uint8_t check[3];  /**< OTP_WR_CHECK response bytes 0..2.                     */
    uint8_t write[3];  /**< OTP_WRITE response bytes 0..2 (burn only).            */
    uint8_t exitOk;    /**< CONFIG_UPDATE left (1) after entering it.             */
    uint8_t liveSent;  /**< REG12_CONTROL 0xCD sent: REG1 on now from the AFE.    */
    uint8_t writeSent; /**< OTP_WRITE was sent (burn image only).                 */
} BmsAfe_OtpReport;

/** Result of the last REG2 request, sent in telemetry. */
typedef enum
{
    BMS_AFE_REG2_NONE = 0,            /**< No request since boot.                         */
    BMS_AFE_REG2_PENDING = 1,         /**< Accepted, not finished yet.                    */
    BMS_AFE_REG2_SWITCHED_ON = 2,     /**< REG12_CONTROL sent with REG2 on.               */
    BMS_AFE_REG2_SWITCHED_OFF = 3,    /**< REG12_CONTROL sent with REG2 off.              */
    BMS_AFE_REG2_NOT_UNSEALED = 4,    /**< SEALED or not initialized: nothing sent.       */
    BMS_AFE_REG2_CONFIG_PENDING = 5,  /**< CONFIG_UPDATE or AFE reset pending: not sent.  */
    BMS_AFE_REG2_REG1_UNEXPECTED = 6, /**< REG1 not on at 3.3 V in REG12 Config: not sent. */
    BMS_AFE_REG2_VOLTAGE = 7,         /**< REG2 powers up on at another voltage: not sent. */
    BMS_AFE_REG2_COMM_ERROR = 8,      /**< An I2C step failed; not retried.               */
    BMS_AFE_REG2_REVERTED = 9,        /**< AFE reset since: power-up setting applies.     */
    BMS_AFE_REG2_EXPIRED = 10         /**< AFE not measuring within 5 s: not sent.        */
} BmsAfe_Reg2Outcome;

/** REG2 as last commanded, sent in telemetry. */
typedef enum
{
    BMS_AFE_REG2_LIVE_POWER_UP = 0, /**< Not commanded since boot or AFE reset.          */
    BMS_AFE_REG2_LIVE_ON = 1,
    BMS_AFE_REG2_LIVE_OFF = 2,
    BMS_AFE_REG2_LIVE_UNKNOWN = 3 /**< The command write failed part way.             */
} BmsAfe_Reg2Live;

/** Last error, sent in telemetry. */
typedef enum
{
    BMS_AFE_ERR_NONE = 0,
    BMS_AFE_ERR_NACK = 1,      /**< Address or data not acknowledged.             */
    BMS_AFE_ERR_TIMEOUT = 2,   /**< Transfer passed its deadline (cancelled).     */
    BMS_AFE_ERR_BUS = 3,       /**< Bus busy, arbitration lost or driver refused. */
    BMS_AFE_ERR_DEVICE_ID = 4, /**< Device number is not 0x7695.                  */
    BMS_AFE_ERR_ECHO = 5,      /**< Subcommand never echoed back.                 */
    BMS_AFE_ERR_CHECKSUM = 6,  /**< Subcommand response checksum wrong.           */
    BMS_AFE_ERR_CFG_MODE = 7,  /**< CONFIG_UPDATE never entered or left.          */
    BMS_AFE_ERR_VERIFY = 8,    /**< A written setting read back different.        */
    BMS_AFE_ERR_SEALED = 9,    /**< Device sealed: settings cannot be written.    */
    BMS_AFE_ERR_DRIVER = 10    /**< I2C driver would not open.                    */
} BmsAfe_Error;

/** Config result bits, sent in telemetry. */
#define BMS_AFE_CFG_APPLIED  (1u << 0) /**< Written inside CONFIG_UPDATE.           */
#define BMS_AFE_CFG_VERIFIED (1u << 1) /**< Every byte read back as written.        */

/*
 * Current-sense shunt across SRP/SRN, in micro-ohm, as the AFE effectively sees
 * it: 67 uOhm, one-point calibration on the bench (2026-12-05). Fitted: two
 * Littelfuse SSA3921L0M30FWR (0.3 mOhm) in parallel; 4.4 mV measured at J5 at
 * 40.6 A (clamp), yet 0.12 mOhm gave -22.74 A: 120 x 22.74 / 40.6 = 67.2 uOhm.
 * The value absorbs whatever loses signal between the shunt and SRP/SRN (still
 * to be measured across C23); recalibrate when the board or shunt changes.
 * The engine writes
 * CC Gain = 7.4768 / Rsense(mOhm) and Capacity Gain = CC Gain x 298261.6178 to
 * AFE RAM (TRM SLUUBY2B 13.2.2.1-2) and USER_AMPS = 10 mA, so CC3 Current
 * (cc3Current x currentUnit) is the real current up to +-327 A in 10 mA steps.
 */
#ifndef BMS_AFE_SHUNT_UOHM
#define BMS_AFE_SHUNT_UOHM (110u)
#endif
#define BMS_AFE_SHUNT_X10_MIN (100u)   /* 10.0 uOhm lower bound for stored shunt */
#define BMS_AFE_SHUNT_X10_MAX (10000u) /* 1000.0 uOhm upper bound for stored shunt */

/* Six thermistors, ntcDc[0..5] = NTC1..NTC6 of the board connector: TS1, DDSG (12S) or TS2 (14S),
 * TS3, CFETOFF, DFETOFF, DCHG (bms_board.h). A reading at or below OPEN is an open circuit (pin pulled to REG18),
 * at or above SHORT a short to ground; neither is a temperature (same limits as the
 * dashboard). */
#define BMS_AFE_NTC_COUNT    (6u)
#define BMS_AFE_NTC_ALL_MASK (0x3Fu)
#define BMS_AFE_NTC_OPEN_DC  (-450) /* -45.0 degC */
#define BMS_AFE_NTC_SHORT_DC (1400) /* 140.0 degC */

/** One finished measurement cycle (published by bms_core.c). */
typedef struct
{
    /** One bit per populated VC channel, in the order used by channelMv. */
    uint16_t cellMap;
    /** Channels whose channelMv the core replaced for charger balance-lead skew (bms_core.c). */
    uint16_t skewMask;
    BmsModel_Result model;               /* populated by the core on publication */
    int16_t channelMv[BMS_AFE_CHANNELS]; /**< VC1..VC16, mV (signed; see skewMask). */
    uint16_t batteryStatus;              /**< Battery Status (0x12).                 */
    uint16_t alarmStatus;                /**< Alarm Status (0x62).                   */
    uint32_t stackMv;                    /**< Stack voltage (0x34), mV, untrimmed.   */
    uint32_t packMv;   /**< Pack voltage reported and protected, mV: the stack (0x34) with the pack trim. */
    uint8_t safety[6]; /**< Safety Alert/Status A, B, C (0x02..07). */
    int16_t ntcDc[6];  /* NTC1..NTC6 (bms_board.h) */
    bool ntcMeasured;
    bool storageActive;  /* application storage mode, separate from MATLAB state */
    uint8_t currentUnit; /* userA scale: 0 unknown, 1..4 = 0.1, 1, 10, 100 mA */
    int16_t dieTempDc;   /**< Internal temperature, 0.1 degC.        */
    uint32_t activeAfeFaults;
    uint32_t latchedAfeFaults;
    uint32_t faultSampleCycle;
    uint32_t cycles;       /**< Completed measurement cycles.          */
    uint32_t readsFailed;  /**< Failed transactions since boot.        */
    uint16_t deviceNumber; /**< From PROBE (0x7695).                   */
    uint16_t appliedCrc;   /**< Thresholds CRC last applied.           */
    uint8_t busRecoveries; /**< Driver reopens (saturating).           */
    uint8_t configFlags;   /**< BMS_AFE_CFG_* bits.                    */
    uint8_t state;         /**< BmsAfe_State.                          */
    uint8_t lastError;     /**< BmsAfe_Error.                          */
    uint8_t reg2Outcome;   /**< BmsAfe_Reg2Outcome.                    */
    uint8_t reg2Live;      /**< BmsAfe_Reg2Live.                       */
    uint8_t reg12Config;   /**< REG12 Config (0x9236) as last read.    */
    uint8_t reg12Sent;     /**< Last REG12_CONTROL byte sent, 0 = none. */
    /* DASTATUS5 (0x0075, TRM Table 4-5), read on slow cycles (1 s awake, 2 s
     * in low power). Max/min cover the inputs enabled in Vcell Mode, so they
     * match the board's cells only when configFlags shows VERIFIED. */
    int16_t afeMaxCellMv;    /**< Max Cell Voltage, mV (AFE).                 */
    int16_t afeMinCellMv;    /**< Min Cell Voltage, mV (AFE).                 */
    uint32_t cellStatsCycle; /**< Cycle these were read in, 0 = not yet.     */
    /* The pack current, from the same DASTATUS5 block (TRM 4.3, 4.6, Table 4-5):
     * CC3 (average of CC3 Samples CC2 conversions, the steadiest of the three
     * filters) in userA (currentUnit), and its raw coulomb counter counts,
     * 24-bit sign-extended, ~29.56 nV per count across SRP-SRN with no gain or
     * offset applied. CC1 and CC2 are not read. */
    int16_t cc3Current;     /**< CC3 Current, userA (+ charging).            */
    int32_t cc3Counts;      /**< CC3 raw counts.                             */
    uint32_t currentsCycle; /**< Cycle these were read in, 0 = not yet.     */
} BmsAfe_Reading;

/* A fault event must outlive the next scan. Keep all quantities needed for
 * simultaneous faults and the status at the edge, without retaining diagnostics,
 * balancing state or SOC bookkeeping. This RAM object is never sent on BLE. */
typedef struct
{
    uint32_t activeAfeFaults;
    uint16_t batteryStatus;
    uint16_t cellMap;
    int16_t channelMv[BMS_AFE_CHANNELS];
    int16_t ntcDc[BMS_AFE_NTC_COUNT];
    int16_t dieTempDc;
    int16_t cc3Current;
    uint8_t currentUnit; /* zero when there has been no CC3 measurement */
    uint8_t batteryState;
    bool ntcMeasured;
} FaultSample;

/* Both pointers are required. Copy values, never pointers into the live scan. */
static inline void FaultSample_Copy(FaultSample *out, const BmsAfe_Reading *sample)
{
    out->activeAfeFaults = sample->activeAfeFaults;
    out->batteryStatus = sample->batteryStatus;
    out->cellMap = sample->cellMap;
    for (uint8_t i = 0u; i < BMS_AFE_CHANNELS; ++i)
    {
        out->channelMv[i] = sample->channelMv[i];
    }
    for (uint8_t i = 0u; i < BMS_AFE_NTC_COUNT; ++i)
    {
        out->ntcDc[i] = sample->ntcDc[i];
    }
    out->dieTempDc = sample->dieTempDc;
    out->cc3Current = sample->cc3Current;
    out->currentUnit = (sample->currentsCycle != 0u) ? sample->currentUnit : 0u;
    out->ntcMeasured = sample->ntcMeasured;
    out->batteryState = sample->storageActive ? 12u : sample->model.batteryState;
}

/**
 * @brief BLE task, once, before the BMS timer starts: open the I2C driver in
 *        callback mode and stage the thresholds to apply.
 * @param[out] published  Where every completed measurement cycle is stored. It belongs to the caller (the core's
 *                        snapshot), lives for ever, and is written only inside BmsAfe_Step(). Never NULL.
 * @return false if the driver will not open (the engine retries via Recover).
 */
bool BmsAfe_Open(uint_least8_t i2cIndex, const BmsThresholds *thresholds, BmsAfe_Reading *published);

typedef void (*BmsAfe_CellsReady)(BmsAfe_Reading *cycle, uint32_t tick);

/**
 * @brief Advance in the BMS SWI. cellsReady runs once after a successful 16-cell burst.
 * @param tick 10 ms ticks since start.
 * @return true when a measurement cycle has just completed and is stored in @p published of BmsAfe_Open().
 */
bool BmsAfe_Step(uint32_t tick, BmsAfe_CellsReady cellsReady);

/** @brief BLE task: true while the engine waits for the I2C driver to be reopened. */
bool BmsAfe_NeedsRecovery(void);

/** @brief Any context: the engine's current state (BmsAfe_State), read only. */
uint8_t BmsAfe_EngineState(void);

/** @brief Any context: the last error now (BmsAfe_Error), also while no cycle completes. */
uint8_t BmsAfe_LastError(void);

/**
 * @brief BLE task: the engine's live state, last error, Battery Status, config
 *        flags and failure counters copied into @p out (other fields untouched).
 *        For telemetry before the first completed cycle, so a stuck probe
 *        shows why (STATUS frame 0xA3).
 */
void BmsAfe_LiveStatus(BmsAfe_Reading *out);
/** Retry and bus-recovery flags, active and latched, for peripheral telemetry. */
uint8_t BmsAfe_FaultBits(void);

/** @brief BLE task: close the I2C driver, free a held bus, reopen. */
void BmsAfe_Recover(void);

/** @brief BLE task: new thresholds; applied and verified at the next opportunity. */
void BmsAfe_RequestConfig(const BmsThresholds *thresholds);

/** @brief BLE task: update BQ76952 recovery time (0x92AF, ms) and OTC delay (0x929B, ms). */
void BmsAfe_SetTiming(uint16_t recoveryMs, uint16_t otDelayMs);

/** @brief BLE task: store effective shunt (0.1 uOhm) for CC/Capacity Gain and 0xB4 telemetry. */
void BmsAfe_SetShunt(uint16_t shuntUohmX10);

/** @brief BLE task: PACK pin gain (Calibration:Voltage:Pack Gain 0x91A0); 0 = factory trim. */
void BmsAfe_SetPackGain(uint16_t gain);

/** @brief Pack Gain the AFE answered with after the last verified setup (0: it does not tell). */
uint16_t BmsAfe_PackGainUsed(void);

#define BMS_AFE_PACK_CAL_SAMPLES (16u) /* raw PACK counts averaged for a calibration */

typedef enum
{
    BMS_AFE_PACK_CAL_BUSY = 0,
    BMS_AFE_PACK_CAL_DONE,
    BMS_AFE_PACK_CAL_FAILED
} BmsAfe_PackCal;

/** @brief BLE task: start averaging the raw PACK counts. @return false if the AFE is not set up. */
bool BmsAfe_StartPackCal(void);

/** @brief BLE task: poll the measurement; DONE gives the gain that makes PACK read @p refMv. */
BmsAfe_PackCal BmsAfe_PackCalResult(uint16_t refMv, uint16_t *gain, uint16_t *counts);

/**
 * @brief Cells the AFE itself reports as balancing (CB_ACTIVE_CELLS read back after each write).
 * @return false until it has answered since bleeding started (then @p maskPtr is 0).
 */
bool BmsAfe_BalanceConfirmed(uint16_t *maskPtr);

/** @brief Return effective shunt in whole micro-ohms used by the active AFE gain settings. */
uint16_t BmsAfe_ShuntUohm(void);

#if BMS_AFE_OTP_PROVISION
/** @brief Any task: copy of the regulator OTP provisioning report (frame 0xB2). */
void BmsAfe_GetOtpReport(BmsAfe_OtpReport *out);
#endif

/**
 * @brief BLE task: switch REG2 on or off. Taken at the start of the next
 *        measurement cycle (after a pending threshold update), checked against
 *        the AFE as described at the top of this file, never retried. A request
 *        not started within 5 s (AFE not measuring) expires. A newer request
 *        replaces one not yet started. Result in BmsAfe_Reading.reg2Outcome.
 */
void BmsAfe_RequestReg2(bool on);
BmsAfe_Reg2Live BmsAfe_Reg2State(void);
/** Outcome of the last completed/attempted REG2 command (BMS_AFE_REG2_*). */
BmsAfe_Reg2Outcome BmsAfe_Reg2Result(void);
/** Configure the 6-bit mask of enabled NTC channels checked for balancing eligibility. */
void BmsAfe_SetNtcMask(uint8_t enabledMask);

/**
 * @brief BLE task: fault-map bits that rose since the last call, cleared as they are taken.
 */
uint32_t BmsAfe_TakeFaultEdges(void);

/**
 * @brief BLE task: fault-map bits that cleared since the last call, cleared as they are taken.
 */
uint32_t BmsAfe_TakeFaultClearEdges(void);

/**
 * @brief BLE task: low power on/off (state chart in Sleep). On: the AFE is
 *        allowed into its SLEEP mode (SLEEP_ENABLE, 24..41 uA; it keeps
 *        measuring every 2 s and leaves SLEEP by itself on a fault or a
 *        charger) and the engine reads everything every 2 s instead of
 *        100 ms. Off: SLEEP_DISABLE, 100 ms again. Taken at the next cycle.
 */
/* Requested populated VC mask, produced in the core SWI. */
void BmsAfe_RequestBalance(uint16_t mask);
/* SWI: request an AFE status read before energizing the external balancer. */
bool BmsAfe_PassiveOff(void);
void BmsAfe_SetLowPower(bool lowPower);
/** BLE task: switch the AFE off (SHUTDOWN subcommand) at the next cycle boundary, with it its
 *  regulators and this MCU. Sealed, it needs two requests within 4 s. */
void BmsAfe_RequestShutdown(void);
/** Current acquisition schedule. Read Battery Status bit 15 separately for actual silicon sleep. */
bool BmsAfe_LowPower(void);

/**
 * @brief BMS software interrupt: 10 ms ticks until the engine next needs to
 *        run, or 0 if it is busy now (the core keeps its 10 ms tick then).
 */
uint32_t BmsAfe_IdleTicks(uint32_t tick);

/** @brief Set by bms_core.c: posts the BMS software interrupt. */
void BmsAfe_SetWakeFn(void (*wakeFn)(void));

#ifdef __cplusplus
}
#endif

#endif /* BQ76952_SM_H */
