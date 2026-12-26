/**
 * @file  bms_core.h
 * @brief Real-time BMS acquisition, DIO23 cutoff protection, and balancing state machines.
 *
 * Driven by a 10 ms TI ClockP timer (backed by CC2340 RTC channel 0 in standby)
 * posting a priority-0 SwiP. Only the BLE application task is an RTOS task;
 * nothing here blocks, and completed readings are published via a seqlocked
 * snapshot for task-level consumers.
 */
#ifndef BMS_CORE_H
#define BMS_CORE_H

#include <stdbool.h>
#include <stdint.h>

#include "bq76952_sm.h"
#include "5_Storage/bms_thresholds.h"
#include "6_SOC_Indicator/bms_features.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief Core SWI base tick period in milliseconds. */
#define BMS_CORE_TICK_MS         (10u)

/** @brief Awake AFE measurement period in 10 ms ticks (100 ms). */
#define BMS_CORE_PERIOD_TICKS    (10u)

/** @brief Low-power (Sleep) AFE measurement period in 10 ms ticks (2 s for responsive wakeup). */
#define BMS_CORE_LP_PERIOD_TICKS (200u)

/**
 * @brief Initialize GPIOs, open the AFE driver, and start the 10 ms RTC-backed ClockP tick.
 *
 * @param[in] pstThresholds  Initial protection thresholds loaded from NVM or defaults.
 *
 * @return true if the timer and SWI started successfully; false otherwise.
 */
bool BmsCore_Start(const BmsThresholds *pstThresholds);

/**
 * @brief Copy the latest completed AFE reading snapshot using a lock-free seqlock.
 *
 * @param[out] pstOut  Destination reading structure.
 *
 * @return true if a consistent reading was copied; false if none is ready or contended.
 */
bool BmsCore_GetReading(BmsAfe_Reading *pstOut);

/**
 * @brief Return the current debounced SW1 hold duration in whole seconds.
 *
 * @return Held seconds (0 when released or during a Sleep wake gesture).
 */
uint16_t BmsCore_ButtonSeconds(void);

/**
 * @brief Return total debounced display button presses since boot (excluding Sleep wakes).
 *
 * @param[out] pu32LastPressMs  Optional output receiving uptime ms of the latest display press.
 *
 * @return Cumulative display button press count.
 */
uint32_t BmsCore_ButtonPresses(uint32_t *pu32LastPressMs);

/**
 * @brief Check whether the acquisition engine is currently running in 2 s low-power mode.
 *
 * @return true if in low-power mode; false when awake.
 */
bool BmsCore_LowPower(void);

/**
 * @brief Return diagnostic count of one-shot standby ClockP waits armed since boot.
 *
 * @return Cumulative wait count.
 */
uint32_t BmsCore_Waits(void);

/**
 * @brief Return saturating count of falling ALERT edges observed while awake.
 *
 * @return Cumulative ALERT edge count.
 */
uint32_t BmsCore_AlertEdges(void);

/**
 * @brief Publish BLE connection state to the core acquisition engine.
 *
 * @param[in] bConnected  True when a BLE central is connected.
 */
void BmsCore_SetConnected(bool bConnected);

/**
 * @brief Query whether BmsCore_Start() has completed initialization.
 *
 * @return true if running; false otherwise.
 */
bool BmsCore_IsRunning(void);

/**
 * @brief Configure staged active/passive balancing delta thresholds in millivolts.
 *
 * @param[in] u8ActiveStartMv   Delta (mV) to enter active balancing stage.
 * @param[in] u8ActiveStopMv    Delta (mV) to hand off from active to passive balancing.
 * @param[in] u8PassiveStopMv   Delta (mV) to stop passive balancing.
 */
void BmsCore_SetBalanceThresholds(uint8_t u8ActiveStartMv, uint8_t u8ActiveStopMv, uint8_t u8PassiveStopMv);

/**
 * @brief Configure Standby passive levelling (BQ76952 host-controlled balancing).
 *
 * In chart Standby, awake, levelling starts once the cell spread has been >= @p u16StartMv
 * for 1 s and ends at <= @p u16StopMv (at least 5 mV); it bleeds at most two non-adjacent
 * cells above lowest + stop, and holds the chart in Standby (pas_bal_en) meanwhile.
 *
 * @param[in] u16StartMv  Spread (mV) that starts levelling (config balStartMv).
 * @param[in] u16StopMv   Spread (mV) that ends levelling (config balStopMv).
 */
void BmsCore_SetLevelling(uint16_t u16StartMv, uint16_t u16StopMv);

/**
 * @brief Configure the Storage state: entry delay and drain target.
 *
 * Storage is entered from chart Sleep after @p u32Minutes (disconnected, no SW1 wake) when a
 * cell is above the target; it keeps the board awake while it drains cells to the target and
 * ends on a 10 s SW1 hold or at the target (to Standby), or on Charge/Discharge.
 *
 * @param[in] u32Minutes   Minutes in Sleep before automatic Storage activates (0 = off).
 * @param[in] u16TargetMv  Target per-cell storage voltage in mV.
 * @param[in] u16FloorMv   Minimum per-cell floor voltage in mV below which bleeding stops.
 */
void BmsCore_SetStorage(uint32_t u32Minutes, uint16_t u16TargetMv, uint16_t u16FloorMv);

/**
 * @brief Set manual BLE charge-enable request (DIO23 remains gated by active faults).
 *
 * @param[in] bAllow  True to allow charging when safe; false for manual cutoff.
 */
void BmsCore_RequestCharge(bool bAllow);

/**
 * @brief Read current commanded DIO23 charge MOSFET level.
 *
 * @return true when DIO23 is High (charging allowed); false when Low (cutoff active).
 */
bool BmsCore_ChargeHigh(void);

/** DIO23 cut-off causes (BmsCore_ChargeStatus.cutReasons); 0 = DIO23 High. Only the BMS faults of
 *  BMS_FAULT_MASK_CHARGE_CUT cut: no peripheral fault, no lost AFE, no open or shorted thermistor.
 *  In Discharge nothing starts a cut; one that started before holds until its fault clears. */
#define BMS_CORE_CUT_CELL_OV  (0x01u) /**< AFE cell overvoltage (COV / COV latch). */
#define BMS_CORE_CUT_OCC      (0x02u) /**< AFE charge overcurrent.                 */
#define BMS_CORE_CUT_OVER_T   (0x04u) /**< A thermistor over the OT trip.          */
#define BMS_CORE_CUT_UNDER_T  (0x08u) /**< A thermistor under the UT trip.         */
#define BMS_CORE_CUT_APP      (0x10u) /**< App command 0x1B 0.                     */
#define BMS_CORE_CUT_PACK_OV   (0x20u) /**< Firmware Pack overvoltage (stack V).    */
#define BMS_CORE_CUT_STARTUP   (0x80u) /**< No protection: clock or SWI failed at start.  */
#define BMS_CORE_CUT_OPEN_WIRE (0x40u) /**< Open wire found in Charge.              */


/** Early warning bitmap bits (BmsCore_WarningMask(), 0xB3[15] and 0xAF[17]). */
#define BMS_CORE_WARN_COV (1u << 0) /**< Cell overvoltage warning active.  */
#define BMS_CORE_WARN_CUV (1u << 1) /**< Cell undervoltage warning active. */
#define BMS_CORE_WARN_OT  (1u << 2) /**< Overtemperature warning active.   */
#define BMS_CORE_WARN_UT  (1u << 3) /**< Undertemperature warning active.  */
#define BMS_CORE_WARN_POV (1u << 4) /**< Pack overvoltage warning active.  */
#define BMS_CORE_WARN_PUV (1u << 5) /**< Pack undervoltage warning active. */

/** DIO23 state and the six thermistors, bit n = ntcDc[n] (NTC1..NTC6). */
typedef struct
{
    uint8_t cutReasons; /**< BMS_CORE_CUT_* bits.                                       */
    uint8_t openMask;   /**< Reads <= -45.0 degC: open circuit, never trips or recovers. */
    uint8_t shortMask;  /**< Reads >= 140.0 degC: short circuit, never trips or recovers. */
    uint8_t overMask;   /**< Charge overtemperature active on this thermistor.          */
    uint8_t underMask;  /**< Charge undertemperature active on this thermistor.         */
} BmsCore_ChargeStatus;

/**
 * @brief Read the DIO23 cut-off causes and the per-thermistor open/short/OT/UT state.
 *
 * @param[out] pstStatus  Snapshot, taken with interrupts off.
 */
void BmsCore_GetChargeStatus(BmsCore_ChargeStatus *pstStatus);

/**
 * @brief Set the charge temperature window every thermistor is held to.
 *
 * DIO23 is cut while any thermistor that reads a real temperature has been >= otTripDc
 * (or <= utTripDc) for the temperature delay, and restored once it has been <= otClearDc
 * (>= utClearDc) for the same delay. Open or shorted thermistors are ignored.
 *
 * @param[in] pstThresholds  Validated thresholds (otTripDc, otClearDc, utTripDc, utClearDc).
 */
void BmsCore_SetTempLimits(const BmsThresholds *pstThresholds);

/**
 * @brief Set how long a thermistor must read open or shorted before it counts (config otDelayMs).
 *
 * @param[in] u16DelayMs  Delay in milliseconds (0 = act on the first reading).
 */
void BmsCore_SetTempDelay(uint16_t u16DelayMs);

/**
 * @brief Set how long all enabled cells must stay past covClearMv / cuvClearMv (config protRecoveryMs)
 *        before software clears an AFE-quantized COV/CUV flag (hardware protection remains armed).
 *
 * @param[in] u16DelayMs  Recovery delay in milliseconds (0 = act on the first valid reading).
 */
void BmsCore_SetRecoveryDelay(uint16_t u16DelayMs);

/**
 * @brief Configure firmware Pack OV and Pack UV protection limits and delays.
 *
 * @param[in] pstThresholds  Validated threshold snapshot (packOv/packUv trip, clear, delay).
 */
void BmsCore_SetPackLimits(const BmsThresholds *pstThresholds);

/**
 * @brief Configure early-warning limits (config covWarn/cuvWarn/otWarn/utWarn/povWarn/puvWarn).
 */
void BmsCore_SetWarnLimits(uint16_t u16CovWarnMv, uint16_t u16CuvWarnMv, int16_t s16OtWarnDc, int16_t s16UtWarnDc,
                           uint16_t u16PovWarn10mV, uint16_t u16PuvWarn10mV, uint16_t u16DetectMs,
                           uint16_t u16RecoveryMs);

/**
 * @brief Return true when any active protection/trip fault is present
 *        (AFE fault, safety status A/B/C, pack OV/UV, or enabled NTC OT/UT).
 */
bool BmsCore_HasActiveFault(void);

/**
 * @brief Return active warning bitmask (BMS_CORE_WARN_* bits 0..5).
 */
uint8_t BmsCore_WarningMask(void);

/** @brief Fault events kept for the log task (it runs far more often than faults come). */
#define BMS_CORE_FAULT_EVENTS (3u)

/** @brief Faults that rose or cleared in one AFE cycle, with that cycle's own reading. */
typedef struct
{
    uint32_t       u32Risen;
    uint32_t       u32Cleared;
    uint32_t       u32Tick;   /**< 10 ms core tick of that cycle                     */
    bool           bHave;     /**< stReading is valid (a cycle completed since boot) */
    BmsAfe_Reading stReading;
} BmsCore_FaultEvent;

/**
 * @brief BLE task: take the oldest fault event.
 *
 * @param[out] pstOut    The event.
 * @param[out] pu32AgeS  Whole seconds since it happened.
 *
 * @return false if there is none.
 */
bool BmsCore_TakeFaultEvent(BmsCore_FaultEvent *pstOut, uint32_t *pu32AgeS);

/** SW1 counts as pressed this long after the press (advertising flag). */
#define BMS_CORE_BUTTON_FLAG_MS (5000u)

/** @brief Any context: SW1 is held, or was pressed within BMS_CORE_BUTTON_FLAG_MS. */
bool BmsCore_ButtonFlag(void);

/**
 * @brief BLE task, about once a second: the lowest cell has reached the shutdown voltage.
 *
 * True at most BMS_CORE_SHUTDOWN_TRIES times, then the board gives up and may sleep. The caller
 * stores what must survive and calls BmsAfe_RequestShutdown().
 */
bool BmsCore_TakeShutdown(void);

/**
 * @brief Configure logical per-cell and pack voltage calibration offsets (mV).
 *
 * @param[in] ps16CellOffsetsMv  Logical cell offset array (indexed 0..u8Count-1, mV).
 * @param[in] u8Count            Number of supplied cell offset entries (clamped to 16).
 * @param[in] s16PackOffsetMv    Pack (stack) voltage offset in mV.
 */
void BmsCore_SetVoltageOffsets(const int16_t *ps16CellOffsetsMv, uint8_t u8Count, int16_t s16PackOffsetMv);

/**
 * @brief Configure per-thermistor temperature offsets (degC) and enabled channel mask.
 *
 * @param[in] ps8OffsetC     Signed per-NTC offset array (degC).
 * @param[in] u8Count        Number of entries supplied (clamped to BMS_AFE_NTC_COUNT).
 * @param[in] u8EnabledMask  Bitmask of enabled thermistors (0x3F = all six).
 */
void BmsCore_SetNtcConfig(const int8_t *ps8OffsetC, uint8_t u8Count, uint8_t u8EnabledMask);

/**
 * @brief Return MCU uptime in milliseconds (10 ms resolution, wraps at 49.7 days).
 *
 * @return Uptime in milliseconds.
 */
uint32_t BmsCore_UptimeMs(void);

/**
 * @brief Return saturating MCU uptime in whole seconds from the 64-bit ClockP tick.
 *
 * @return Uptime in seconds.
 */
uint32_t BmsCore_UptimeSeconds(void);

/**
 * @brief Return the last passive cell-balancing VC channel bitmask requested from the AFE.
 */
uint16_t BmsCore_BalanceMask(void);

/**
 * @brief Return the active 6-bit bitmask of configured temperature sensors (bits 0..5).
 */
uint8_t BmsCore_NtcEnabledMask(void);

/** @brief Answer to a Storage start/stop command (ACK byte 4 of 0x1E 03). */
typedef enum
{
    BMS_CORE_STORAGE_OK = 0,        /**< Accepted: takes effect with the next reading.            */
    BMS_CORE_STORAGE_NOT_IDLE = 1,  /**< Not in Standby or Sleep, or no valid reading yet.        */
    BMS_CORE_STORAGE_FAULT = 2,     /**< An active fault forbids balancing.                       */
    BMS_CORE_STORAGE_AT_TARGET = 3, /**< No cell is more than 10 mV above the target.             */
    BMS_CORE_STORAGE_BLOCKED = 4    /**< Bleeding not allowed now: a thermistor outside 10..60 C or
                                         not fitted, AFE hot or not set up, charging cut, or a cell at OV. */
} BmsCore_StorageAnswer;

/** @brief BLE task: enter Storage now (Standby or Sleep only), or leave it for Standby. */
BmsCore_StorageAnswer BmsCore_RequestStorage(bool bEnter);

/** @brief Per-cell voltage Storage drains to, mV (storageMv, never below the balancing floor). */
uint16_t BmsCore_StorageTarget(void);

/**
 * @brief Return 0 (unavailable), 1 (Standby), or 2 (Configuration confirmation) without copying BmsAfe_Reading.
 */
uint8_t BmsCore_ConfigWindowState(void);

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
/**
 * @brief Simulate a 3 s SW1 hold strictly for configuration confirmation in Standby.
 *
 * Does not increment display presses, wake Sleep, exit Storage, or arm cycle reset.
 *
 * @return true if accepted in Standby; false otherwise.
 */
bool BmsCore_TriggerSw1Confirm(void);
#endif

/**
 * @brief Service task-context AFE operations (reopening wedged I2C driver) safely.
 */
void BmsCore_ServiceFromTask(void);

#ifdef __cplusplus
}
#endif

#endif /* BMS_CORE_H */
