/**
 * @file  bms_telemetry.h
 * @brief BMS GATT service (0xFFF0) and the compact telemetry format.
 *
 * BLE application task only. Notifications on 0xFFF4, 20 bytes each (one
 * link-layer packet at 27-byte PDUs), one frame every 333 ms in rotation:
 *
 *  [0] frame type, [1] set sequence (same for the frames of one set)
 *  0xA1 CELLS_A : [2..17] cells 1..8 uint16 mV, [18..19] stack uint16 10 mV
 *  0xA2 CELLS_B : [2..13] cells 9..14 uint16 mV, [14..15] die temp int16 0.1 C,
 *                 [16..17] Battery Status, [18..19] Alarm Status
 *  0xA3 STATUS  : [2..4] Safety Status A/B/C, [5] AFE state, [6] last error,
 *                 [7] config flags (bit0 applied, bit1 verified),
 *                 [8..9] applied thresholds CRC, [10..11] stored thresholds CRC,
 *                 [12] thresholds source, [13] I2C driver recoveries,
 *                 [14..15] failed reads (saturating), [16..19] uptime s
 *  0xA4 THR_A   : [2..19] thresholds fields 0..8 (uint16/int16 each)
 *  0xA5 THR_B   : [2..7] thresholds fields 9..11
 *  0xA6 ACK     : [2] command, [3] result (0 ok, 1 bad length, 2 bad id,
 *                 3 out of range, 4 NVM write failed, 5 unknown command)
 *  0xA7 HEALTH  : [2..5] tick uptime ms, [6..9] completed AFE cycles at the
 *                 start of this set, [10..13] peak SWI elapsed us since boot,
 *                 [14..15] pack current (AFE CC2), signed 10 mA, + charging,
 *                 0x8000 = not measured yet (every set, ~2 s), [16..19]
 *                 notification API failures. Little endian.
 *                 Sent even if the AFE has never produced a sample.
 *  0xAF CELL_STATS: AFE cell extrema, delta and sum. With bit 2 of byte 16
 *                 set, bytes 17..19 hold the valid model step count modulo 2^24.
 *  0xB0 INPUTS  : [2..5] mean V, [6..9] SOC input V, [10..13] chart slope V/s
 *                 (binary32), [14..15] chart voltage in 100 uV, [16..17] interval
 *                 in 10 ms ticks, [18] chart state in low nibble, bit 6 ready,
 *                 bit 7 valid step, [19] last Charge exit (0 none, 1 timer, 2 falling).
 *  0xB3 BENCH: [2..5] cumulative positive SOC points, [6..7] signed CC2 raw,
 *       [8] scale (0 unknown, 1..4 = 0.1/1/10/100 mA), [9] commanded DIO23 level.
 *       Write 0x1B level 0 0 to set DIO23 (0 low, 1 high).
 *  0xB1 MODEL_CYC: slow page after 0xAB. [2..5] MATLAB V003 Vxx_asw_cycle_count
 *                 (binary32, starts at 1, whole count restored from NV), [6..9] its capacity sum
 *                 (binary32, +0.25 per SOC % change, a cycle at 50), [10..13] valid
 *                 model steps since boot, [14..17] AFE cycle, [18] cycle chart
 *                 state (1 summing, 2 reset), [19] bit 0 last step valid.
 *  0xB2 OTP     : regulator OTP provisioning images only (BMS_AFE_OTP_PROVISION),
 *                 slow page after 0xB1. [2] 1 trial / 2 burn, [3] BmsAfe_OtpOutcome,
 *                 [4..5] Battery Status as found, [6] REG0 / [7] REG12 Config as
 *                 found, [8] / [9] read back after the RAM write, [10..12]
 *                 OTP_WR_CHECK bytes, [13..15] OTP_WRITE bytes, [16] bit0 left
 *                 CONFIG_UPDATE, bit1 REG12_CONTROL 0xCD sent (REG1 on now), bit2
 *                 OTP_WRITE sent, [17] REG12 target 0xCD, [18] REG0 target 0x01,
 *                 [19] AFE engine state now.
 *  0xA8 MEMORY  : [2..5] current free RTOS heap bytes, [6..9] lifetime minimum,
 *                 [10..11] BLE application task stack minimum free bytes,
 *                 [12..13] disconnect count since boot, [14] last GAP reason,
 *                 [15] usage storage status (0 OK, 1 unreadable, 2 write failed),
 *                 [16..19] raw PMCTL reset reason.
 *  0xA9 MODEL   : [2] SOC percent, [3] estimator state, [4] chart state,
 *                 [5] ready after 20 valid samples, [6..9] sample cycle,
 *                 [10..13] ALERT falling edges, [14..15] SW1 held seconds,
 *                 [16..19] usage seconds.
 *  0xAA NTC     : [2..13] six signed deci-Celsius values in board order,
 *                 [14] measured pin mask, [15] low nibble active and high nibble latched
 *                 faults (retry, recovery, notification error, usage storage),
 *                 [16..19] parent sample cycle.
 *  0xAB AFE fault map: active [2..5], latched [6..9], sample cycle [10..13].
 *       Original production bit numbering. A zero cycle means no sample yet.
 *       REG2: [14] last request outcome (BmsAfe_Reg2Outcome), [15] commanded
 *       state (BmsAfe_Reg2Live), [16] REG12 Config as read, [17] last
 *       REG12_CONTROL byte sent (0 = none since boot), [18..19] fault log
 *       newest sequence, low 16 bits (changes when a record is added).
 *  0xAC LOG     : [2] age asked for, [3] part 0..2 (0x80 = no such record or
 *                 damaged), [4..19] bytes 16*part .. +15 of the 48-byte record
 *                 (BmsFaultLog_Record, bms_fault_log.h, little endian).
 * Cells are the used AFE inputs (thresholds cellMap) in channel order.
 *
 * Commands on 0xFFF3 are four bytes except 0x13 (nine bytes).
 *  0x13 + uint64 LE Unix seconds: synchronize the RAM clock.
 *  0x14 0 0 0: read the clock. Both return seconds in ACK bytes 4..11.
 *  Zero time means unsynchronized.
 *  0x10 0 0 0       read thresholds (answered with 0xA4 and 0xA5)
 *  0x11 id lo hi    set thresholds field id (0..11) to value; the whole set
 *                   is validated, stored to NVM, applied and verified on the AFE
 *  0x12 0 0 0       restore defaults (stored, applied)
 *  0x15 s 0 0       REG2 off (s = 0) or on (s = 1); the ACK means queued, the
 *                   result follows in 0xAB (see bq76952_sm.h for the checks)
 *  0x16 a 0 0       fault log: record a places back (0 newest .. 43), then
 *                   three 0xAC frames; a = 0xFF: summary only. The ACK carries
 *                   the summary: [4..7] newest sequence, [8] stored, [9] depth,
 *                   [10..11] write failures, [12..13] merged batches,
 *                   [14] write tokens, [15] status (bit0 read error at start,
 *                   bit1 last write failed), [16..19] faults waiting to be written.
 *  0x17 0 0 0       configuration read (no change). ACK [4..6] firmware
 *                   major.minor.patch, [7] protocol version, [8..9] AFE device
 *                   number, [10..11] cell map, [12] AFE config flags, [13] REG12
 *                   Config, [14..15] applied thresholds CRC, [16..17] stored
 *                   CRC, [18] thresholds source, [19] AFE state; then 0xAD.
 *  0xAD INFO    : advertising [2..3] payloads published, [4..5] refused,
 *                 [6..7] re-enabled after a refused load, [8] last refusal
 *                 status, [9] attached; [10] advertising format, [11] fault
 *                 log depth; [12..13] stalled-link disconnect requests since
 *                 boot, [14] status of the last one (0xFF none; see
 *                 bms_link_guard.h); why the previous run reset itself
 *                 (bms_recovery.h): [15] source (0 none), [16] code,
 *                 [17] sub, [18] minutes it had run; [19] 0x80 = fields
 *                 present, bit 0 = hardware watchdog armed.
 *                 (Answer to 0x17.) Thresholds: command 0x10.
 *  0x18 w 0 0       configuration record (bms_config.h): w 0 live, 1 staged,
 *                   0xFF summary only. ACK [4] state (0 idle, 1 editing,
 *                   2 waiting for SW1), [5] last result, [6] source, [7] seconds
 *                   left to confirm, [8..11] NV sequence, [12..13] CRC16,
 *                   [14..15] record size (152), [16] parts (10), [17] password
 *                   set, [18] shunt calibration writable, [19] record version;
 *                   then the parts as 0xAE.
 *  0xAE CONFIG  : [2] 0 live / 1 staged, [3] part, [4..19] record bytes
 *                 16*part..+15 (password bytes always zero).
 *  0x19 f i n d[n]  write field f of the staged copy (4 + n bytes, n <= 16):
 *                   numbers: i = element, n = element size; text: i = byte
 *                   offset (0 clears the text), n = bytes.
 *  0x1A 1 0 0       submit the staged copy (whole-record check), then hold SW1
 *                   3 s within 12 s with the central connected to apply and
 *                   store it; 0x1A 0 0 0 discards it.
 *  ACK results also: 6 field not writable in this build, 7 not now.
 * Field ids: 0 covTripMv, 1 covClearMv, 2 cuvTripMv, 3 cuvClearMv,
 * 4 covDelayMs, 5 cuvDelayMs, 6 fullChargeMv, 7 otTripDc, 8 otClearDc,
 * 9 utTripDc, 10 utClearDc, 11 cellMap.
 */
/* The central assembles the sequenced cell pages before displaying a pack snapshot.
 * Memory, model, fault and command pages share the same notification characteristic. */
#ifndef BMS_TELEMETRY_H
#define BMS_TELEMETRY_H

#include <stdint.h>

#include "5_Storage/bms_thresholds.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** Record the GAP termination reason in RAM for the next connection. */
void BmsTelemetry_LinkTerminated(uint16_t handle, uint8_t reason);

/**
 * @brief BLE task, from App_StackInitDoneHandler: register the service and
 *        start the 333 ms frame timer. @p thresholds and @p source are the
 *        values loaded from NVM at start.
 * @return SUCCESS or a stack status.
 */
uint8_t BmsTelemetry_Start(const BmsThresholds *thresholds, BmsThresholds_Source source);

#ifdef __cplusplus
}
#endif

#endif /* BMS_TELEMETRY_H */
