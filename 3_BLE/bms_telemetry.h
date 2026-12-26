/**
 * @file  bms_telemetry.h
 * @brief BMS GATT service (0xFFF0) and the compact telemetry format (protocol v6).
 *
 * BLE application task only. Notifications on 0xFFF4, 20 bytes each (one
 * link-layer packet at 27-byte PDUs), one frame every 333 ms in rotation:
 *
 *  [0] frame type, [1] set sequence (same for the frames of one set)
 *  0xA1 CELLS_A   : [2..17] cells 1..8 uint16 mV, [18..19] stack uint16 10 mV
 *  0xA2 CELLS_B   : [2..13] cells 9..14 uint16 mV, [14..15] die temp int16 0.1 C,
 *                   [16..17] Battery Status, [18..19] Alarm Status
 *  0xA3 STATUS    : [2..4] Safety Status A/B/C, [5] AFE state, [6] last error,
 *                   [7] config flags (bit0 applied, bit1 verified),
 *                   [8..9] applied thresholds CRC, [10..11] stored thresholds CRC,
 *                   [12] thresholds source, [13] I2C driver recoveries,
 *                   [14..15] failed reads (saturating), [16..19] uptime s
 *  0xA4 THR_A     : [2..19] thresholds fields 0..8 (uint16/int16 each)
 *  0xA5 THR_B     : [2..7] thresholds fields 9..11
 *  0xB5 THR_C     : [2..13] Pack OV/UV threshold fields 18..23 (0x10 ACK[4]=3)
 *  0xA6 ACK       : [2] command, [3] result (0 ok, 1 bad length, 2 bad id,
 *                   3 out of range, 4 NVM write failed, 5 unknown command)
 *  0xA7 HEALTH    : [2..5] tick uptime ms, [6..9] completed AFE cycles at the
 *                   start of this set, [10..13] reserved,
 *                   [14..15] pack current (AFE CC3, ~1 s), signed 10 mA, + charging,
 *                   0x8000 = not measured yet, [16..19] notification API failures.
 *  0xAF CELL_STATS: AFE cell extrema, delta and sum.
 *  0xB3 BENCH     : [2..5] cumulative positive SOC points, [6..7] signed CC3 raw,
 *                   [8] scale (0 unknown/not read yet, 1..4 = 0.1/1/10/100 mA), [9] DIO23 level.
 *  0xB4 CURRENTS  : [2..3] CC3 userA, [4..7] CC3 raw counts (~29.56 nV each),
 *                   [8] userA unit 1..4 (0 unknown), [9..10] shunt uOhm,
 *                   [11] cycles since DASTATUS5 was read (0xFF = not yet).
 *  0xB1 MODEL_CYC : slow page after 0xAB. [2..5] cycle count (binary32),
 *                   [6..9] capacity sum (binary32), [14..17] AFE cycle,
 *                   [18] cycle chart state, [19] bit 0 last step valid.
 *  0xB2 OTP       : regulator OTP provisioning images only (BMS_AFE_OTP_PROVISION).
 *  0xA8 MEMORY    : [12..13] disconnect count, [14] last GAP reason,
 *                   [15] usage storage status, [16..19] raw PMCTL reset reason.
 *  0xA9 MODEL     : [2] SOC percent, [4] chart state, [5] ready,
 *                   [6..9] sample cycle, [10..11] passive balance mask (0x0083),
 *                   [12..13] storage target mV, [16..19] usage seconds.
 *  0xAA NTC       : [2..13] six signed deci-Celsius values, [14] measured mask,
 *                   [15] peripheral faults, [16..19] sample cycle.
 *  0xAB FAULT_MAP : active [2..5], latched [6..9], cycle [10..13], REG2 [14..17],
 *                   [18..19] fault log newest sequence low 16 bits.
 *  0xAC LOG       : [2] age, [3] part 0..2 (0x80 = missing/damaged), [4..19] payload.
 */
#ifndef BMS_TELEMETRY_H
#define BMS_TELEMETRY_H

#include <stdbool.h>
#include <stdint.h>

#include "5_Storage/bms_thresholds.h"

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief Record a GAP link termination reason for telemetry frame 0xA8.
 *
 * @param[in] u16Handle  GAP connection handle that disconnected.
 * @param[in] u8Reason   HCI/GAP disconnect reason byte.
 */
void BmsTelemetry_LinkTerminated(uint16_t u16Handle, uint8_t u8Reason);

/**
 * @brief Register the BMS GATT service (0xFFF0) and apply initial telemetry state.
 *
 * @param[in] pstThresholds  Loaded protection thresholds.
 * @param[in] eSource        Origin of @p pstThresholds (NVM or defaults).
 *
 * @return SUCCESS or a TI BLE stack status code.
 */
uint8_t BmsTelemetry_Start(const BmsThresholds *pstThresholds, BmsThresholds_Source eSource);

/**
 * @brief Store the scheduler slot ID assigned to BmsTelemetry_ServiceBle().
 *
 * @param[in] u8TaskId  Scheduler slot ID returned by BmsSched_RegisterTask().
 */
void BmsTelemetry_SetBleTaskId(uint8_t u8TaskId);

/**
 * @brief Record whether the hardware watchdog opened successfully for frame 0xAD.
 *
 * @param[in] bActive  True if CONFIG_WATCHDOG0 is running.
 */
void BmsTelemetry_SetWatchdogActive(bool bActive);

/**
 * @brief Scheduler task: synchronize advertising and wake cadence with low-power state.
 *
 * @param[in] u32NowMs  Current scheduler millisecond timestamp.
 */
void BmsTelemetry_SyncPowerMode(uint32_t u32NowMs);

/**
 * @brief BLE task, GAP link established: leave the low-power scheduler and
 *        telemetry cadence at once instead of at the next 2 s wake.
 */
void BmsTelemetry_LinkUp(void);

/**
 * @brief Scheduler task: drain AFE fault edges and persist logs after 60 s startup delay.
 *
 * @param[in] u32NowMs  Current scheduler millisecond timestamp.
 */
void BmsTelemetry_ServiceFaultLog(uint32_t u32NowMs);

/**
 * @brief A deliberate reset follows: write the faults that still wait (BLE task).
 */
void BmsTelemetry_SaveBeforeReset(void);

/**
 * @brief Scheduler task: step SW1 configuration confirmation and apply live updates.
 *
 * @param[in] u32NowMs  Current scheduler millisecond timestamp.
 */
void BmsTelemetry_ServiceConfig(uint32_t u32NowMs);

/**
 * @brief Record an active or latched BLE / radio fault bit into peripheral faults (0xAA[15]).
 *
 * @param[in] bActive  True to assert active bit 2 and latch bit 6; false to clear active bit only.
 */
void BmsTelemetry_ReportRadioFault(bool bActive);

/**
 * @brief Scheduler task: update advertising, link guard, and GATT telemetry streaming.
 *
 * @param[in] u32NowMs  Current scheduler millisecond timestamp.
 */
void BmsTelemetry_ServiceBle(uint32_t u32NowMs);

#ifdef __cplusplus
}
#endif

#endif /* BMS_TELEMETRY_H */
