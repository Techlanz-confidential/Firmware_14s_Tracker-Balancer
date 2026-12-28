/**
 * @file  bq76952_sm.c
 * @brief Non-blocking BQ76952 engine (see bq76952_sm.h).
 *
 * Protocol per TI SLUUBY2B (BQ76952 TRM) and SLUAA11 (BQ769x2 Software
 * Development Guide): direct commands are register reads with clock
 * stretching; subcommands write 0x3E/0x3F, then 0x3E is read until it echoes
 * the command (0xFF while busy), then 0x60/0x61 give checksum and length and
 * the data is read from 0x40. RAM writes put the address at 0x3E/0x3F, data at
 * 0x40.., and checksum and length at 0x60/0x61. I2C CRC mode is off
 * (device default).
 *
 * Every wait is a timer state counted in 10 ms ticks, never a delay loop.
 *
 *   State machine (afe_state), one script of I2C operations per state:
 *
 *   IDLE --Open--> PROBE --> CONFIG --> VERIFY --> WAKE --> RUN --+--> (every 100 ms, 2 s in low power)
 *                    ^         ^          |         ^        |    |
 *                    |         |          | differs |        |    +--> REG2: switch the 5 V rail
 *                    |         +--BACKOFF-+         |        |
 *                    |              ^               +--------+ SLEEP permission, SHUTDOWN
 *                    |              |                        |
 *                    |              +---- NACK, timeout -----+---- AFE reset or new settings --> CONFIG
 *                    |                    three in a row
 *                    +--- RECOVER <------------+      (the BLE task closes and reopens the I2C driver)
 *
 *   PROBE   Battery Status and device number: is it a BQ76952, sealed, reset?
 *   CONFIG  SET_CFGUPDATE, write the table afe_writes[], EXIT_CFGUPDATE
 *   VERIFY  read every setting back and compare; only then is configFlags = 3
 *   RUN     one measurement cycle (Afe_CycleOp)
 *
 *   One cycle in RUN:
 *
 *     0x12 Battery Status -> 0x14..0x33 cells -> cellsReady(): models -> 0x34 stack -> 0x62 alarm
 *                                                                                        |
 *                            fast cycle: balancing command if due, done <----------------+
 *                            slow cycle (every tenth, each one in low power): 0x02 safety A..C,
 *                              0x68 temperatures, 0x0A permanent fail, DASTATUS5 current and extremes, alarm clear
 *                                                                                        |
 *                                        *afe_published = afe_work, cycles++  <----------+
 *
 *   One operation (Afe_RunOp) never waits:
 *
 *     I2C_transfer(callback mode) -> return -> Afe_I2cCallback() posts the SWI -> Afe_Poll() takes the result
 *                                              no answer in time: the 10 ms tick finds it and cancels
 */
#include "bq76952_sm.h"

#include <stddef.h>
#include <string.h>

#include <ti/drivers/GPIO.h>
#include <ti/drivers/dpl/HwiP.h>
#include <ti/drivers/dpl/SemaphoreP.h>
#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(inc/hw_types.h)
#include DeviceFamily_constructPath(inc/hw_memmap.h)
#include DeviceFamily_constructPath(inc/hw_systim.h)
/* clang-format on */
#include "ti_drivers_config.h"
#include "1_Init/bms_board.h"
#include "1_Init/bms_build_config.h"
#include "1_Init/bms_version.h"
#include "5_Storage/bms_current_cal.h"
#include "6_SOC_Indicator/bms_features.h"

/* Bus-busy probe and the standby constraint: target only (the gcc host tests
 * stub ti/drivers without these and supply Test_I2cBusBusy instead). */
#if defined(__ti__) || defined(__TI_COMPILER_VERSION__)
#define AFE_HW_BUS_PROBE (1)
#include <ti/drivers/Power.h>
#include <ti/drivers/power/PowerCC23X0.h>
#include <ti/drivers/i2c/I2CLPF3.h>
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/i2c.h)
/* clang-format on */
#else
#define AFE_HW_BUS_PROBE (0)
extern bool Test_I2cBusBusy(void);     /* host test: another master on the bus */
extern void Test_ReleaseStandby(void); /* host test: forced close released the constraint */
#endif

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

#define AFE_I2C_ADDRESS   (0x08u)   /* 7-bit, device default */
#define AFE_DEVICE_NUMBER (0x7695u) /* DEVICE_NUMBER answer of a BQ76952 */

#define AFE_CMD_SAFETY_ALERT_A (0x02u) /* 6 bytes: alert/status A, B, C */
#define AFE_CMD_BATTERY_STATUS (0x12u) /* 2 bytes: security, CFGUPDATE, POR, SLEEP */
#define AFE_CMD_CELL1          (0x14u) /* 32 bytes: VC1..VC16 */
#define AFE_CMD_STACK          (0x34u) /* 4 bytes: stack, then PACK pin (0x36), user units */
#define AFE_CMD_SUBCMD         (0x3Eu) /* 0x3E/0x3F: subcommand address, echo */
#define AFE_CMD_DATA           (0x40u) /* 0x40..0x5F: 32-byte transfer buffer */
#define AFE_CMD_CHECKSUM       (0x60u) /* 0x60 checksum (read alone, after the data) */
#define AFE_CMD_LENGTH         (0x61u) /* 0x61 length (read alone, before the data) */
#define AFE_CMD_ALARM_STATUS   (0x62u) /* 2 bytes, latched; write 1s to clear */
#define AFE_CMD_INT_TEMP       (0x68u) /* First direct temperature register (0.1 K) */
#define AFE_TEMP_BYTES         (20u)   /* 0x68 through DDSG at 0x7A..0x7B */

#define AFE_SUB_DEVICE_NUMBER (0x0001u) /* 2 data bytes */
#define AFE_SUB_CONFIG_ENTER  (0x0090u) /* SET_CFGUPDATE: protections paused */
#define AFE_SUB_CONFIG_EXIT   (0x0092u) /* EXIT_CFGUPDATE: settings take effect */
#define AFE_SUB_SLEEP_ENABLE  (0x0099u) /* TRM 7.3: AFE may enter SLEEP (24..41 uA) */
#define AFE_SUB_SLEEP_DISABLE (0x009Au) /* AFE stays in NORMAL mode */
#define AFE_SUB_SHUTDOWN      (0x0010u) /* TRM 7.5: once if unsealed, twice within 4 s if sealed */
#define AFE_SUB_REG12_CONTROL (0x0098u) /* 1 data byte, REG12 Config layout; RAM only */
#define AFE_SUB_DASTATUS5     (0x0075u) /* 32 bytes; 4..5 max cell, 6..7 min cell, 8..9 sum (TRM Table 4-5) */
#define AFE_SUB_READ_CAL1     (0xF081u) /* 6..7: raw PACK pin counts (TRM 12.4; not when sealed) */
#define AFE_READ_CAL1_LEN     (8u)      /* bytes used: sample counter, CC2 counts, PACK counts */
#define AFE_DASTATUS5_LEN     (10u)     /* bytes used: VREG18, VSS, max, min, sum */

#define AFE_BATT_CFGUPDATE     (1u << 0)  /* in CONFIG_UPDATE mode */
#define AFE_BATT_SLEEP_ALLOWED (1u << 2)  /* SLEEP_EN: the AFE may sleep */
#define AFE_BATT_SLEEP         (1u << 15) /* the AFE is in SLEEP now */
#define AFE_BATT_RSVD          (1u << 14) /* TRM 12.2.16: always 0. 1 means a corrupted read */
#define AFE_BATT_SS            (1u << 11) /* an enabled safety fault is triggered */
#define AFE_ALARM_SSBC         (1u << 15) /* Alarm Status: a bit in Safety Status B or C */
#define AFE_ALARM_SSA          (1u << 14) /* Alarm Status: a bit in Safety Status A */
#define AFE_BATT_POR           (1u << 3)  /* reset since the bit was cleared (settings lost) */
#define AFE_BATT_SEC_MASK      (3u << 8)  /* SEC1:0 security state */
#define AFE_BATT_SEC_SEALED    (3u << 8)  /* sealed: no data memory access */
#define AFE_BATT_SEC_NOT_READY (0u << 8)  /* TRM 12.2.16: device has not initialized yet */
#define AFE_BATT_SEC_FULL      (1u << 8)  /* full access */
#define AFE_BATT_SEC_UNSEALED  (2u << 8)  /* unsealed */

/* REG12 Config / REG12_CONTROL byte (TRM 13.3.2.2): REG2V 7..5, REG2_EN 4,
 * REG1V 3..1, REG1_EN 0; voltage code 6 = 3.3 V. */
#define AFE_DM_REG12_CONFIG (0x9236u) /* REG12 Config, 1 byte */
#define AFE_REG1_MASK       (0x0Fu)   /* REG1V and REG1_EN bits */
#define AFE_REG1_ON_3V3     (0x0Du)   /* REG1 on at 3.3 V (MCU supply) */
#define AFE_REG2_EN         (0x10u)   /* REG2 enable bit */
#define AFE_REG2V_MASK      (0xE0u)   /* REG2 voltage code bits */
#define AFE_REG2V_3V3       (0xC0u)   /* REG2 voltage code 6 = 3.3 V */

/* Data memory (TRM SLUUBY2B 13.3). */
#define AFE_DM_SHUT_CELL_MV       (0x923Fu) /* 2 bytes, 0 = off */
#define AFE_DM_SHUT_STACK         (0x9241u) /* 2 bytes, 0 = off */
#define AFE_DM_AUTO_SHUT_MIN      (0x9254u) /* 1 byte,  0 = off */
#define AFE_DM_PROT_A             (0x9261u) /* Enabled Protections A, 1 byte */
#define AFE_DM_PROT_B             (0x9262u) /* Enabled Protections B, 1 byte */
#define AFE_DM_PROT_C             (0x9263u) /* Enabled Protections C, 1 byte (0: none) */
#define AFE_DM_CUV_THRESHOLD      (0x9275u) /* 1 byte, 50.6 mV units */
#define AFE_DM_CUV_DELAY          (0x9276u) /* 2 bytes, 3.3 ms units */
#define AFE_DM_COV_THRESHOLD      (0x9278u) /* 1 byte, 50.6 mV units */
#define AFE_DM_COV_DELAY          (0x9279u) /* 2 bytes, 3.3 ms units */
#define AFE_DM_CUV_HYST           (0x927Bu) /* 1 byte, 50.6 mV units */
#define AFE_DM_COV_HYST           (0x927Cu) /* 1 byte, 50.6 mV units */
#define AFE_DM_OCC_THRESHOLD      (0x9280u) /* Protections:OCC:Threshold, U1 (2 mV/LSB, 2..62)       */
#define AFE_DM_OCC_DELAY          (0x9281u) /* Protections:OCC:Delay, U1 (3.3 ms/LSB + 6.6 ms)        */
#define AFE_DM_OCD1_THRESHOLD     (0x9282u) /* Protections:OCD1:Threshold, U1 (2 mV/LSB, 2..100)      */
#define AFE_DM_OCD1_DELAY         (0x9283u) /* Protections:OCD1:Delay, as OCC                         */
#define AFE_DM_OCD2_THRESHOLD     (0x9284u) /* Protections:OCD2:Threshold, as OCD1                    */
#define AFE_DM_OCD2_DELAY         (0x9285u) /* Protections:OCD2:Delay, as OCC                         */
#define AFE_DM_OCC_RECOVERY       (0x9288u) /* Protections:OCC:Recovery Threshold, I2: current <= it  */
#define AFE_DM_OCD_RECOVERY       (0x928Du) /* Protections:OCD:Recovery Threshold, I2: current >= it  */
#define AFE_DM_OTC_THRESHOLD      (0x929Au) /* Protections:OTC:Threshold, I1 (1 degC/LSB) */
#define AFE_DM_OTC_DELAY          (0x929Bu) /* Protections:OTC:Delay, U1 (1 s/LSB, 0..255) */
#define AFE_DM_OTC_RECOVERY       (0x929Cu) /* Protections:OTC:Recovery, I1 (1 degC/LSB)  */
#define AFE_DM_OTINT_THRESHOLD    (0x92A3u) /* Protections:OTINT:Threshold, I1 (1 degC/LSB) */
#define AFE_DM_OTINT_DELAY        (0x92A4u) /* Protections:OTINT:Delay, U1 (1 s/LSB)        */
#define AFE_DM_OTINT_RECOVERY     (0x92A5u) /* Protections:OTINT:Recovery, I1 (1 degC/LSB)  */
#define AFE_DM_PROT_RECOVERY_TIME (0x92AFu) /* Protections:Recovery:Time, U1 (1 s/LSB)    */
/* CC3 averages this many 3 ms conversions (TRM 4.3, 13.3.2.20; default 80). It is read once a second:
 * 255 makes that 0.77 s of the second instead of 0.24 s, so a changing current is counted properly. */
#define AFE_DM_CC3_SAMPLES   (0x9307u)
#define AFE_CC3_SAMPLES      (255u)
#define AFE_DM_DA_CONFIG     (0x9303u) /* 1 byte; bit 2 USER_VOLTS_CV: 1 = 10 mV units */
#define AFE_DM_VCELL_MODE    (0x9304u) /* 2 bytes */
#define AFE_DA_USER_VOLTS_CV (1u << 2) /* DA Configuration bit 2 */

/*
 * Current sense, TRM SLUUBY2B. SRP-SRN is digitized over +-200 mV (4.3), so a
 * 0.12 mOhm shunt is linear far past 100 A (12 mV). The limit is the 16-bit
 * current in userA (CC3, read from DASTATUS5): +-32.767 A at the default 1 mA,
 * +-327.67 A at 10 mA (Table 4-3, DA Configuration USER_AMPS = 2, 13.3.2.18).
 * CC Gain = 7.4768 / Rsense(mOhm) (13.2.2.1, its default is the 1 mOhm value; this board
 * uses the trimmed 7.5684 below),
 * Capacity Gain = CC Gain x 298261.6178 (13.2.2.2); both IEEE-754 F4.
 */
#define AFE_DM_CC_GAIN        (0x91A8u) /* Calibration:Current:CC Gain, F4       */
#define AFE_DM_CAP_GAIN       (0x91ACu) /* Calibration:Current:Capacity Gain, F4 */
#define AFE_DM_PACK_GAIN      (0x91A0u) /* Calibration:Voltage:Pack Gain, U2; 0 = factory trim */
#define AFE_DA_USER_AMPS_MASK (0x03u)
#define AFE_DA_USER_AMPS_10MA (0x02u) /* centiamp userA */
#define AFE_CC_GAIN_X10       (7.5684F * 10000.0F)
#define AFE_CAP_GAIN_FACTOR   (298261.6178F)
#define AFE_DM_POWER_CONFIG   (0x9234u) /* TRM 13.3.2.1: Power Config (0x2982 default; bit 4 CB_LOOP_SLOW_0) */
/* Half-speed ADC scan during cell balancing (SLUAA81A p.13). WK_SPD 0: the slow, quiet wake comparator (6 uV).
 * The factory setting 2 "may exhibit a large offset level and should not be used" (TRM 7.3): it wakes the AFE
 * from SLEEP again and again. */
#define AFE_DM_POWER_CFG_VALUE (0x2990u)
/* In SLEEP the AFE wakes itself above these. Over the 110 uOhm shunt the factory 20 mA and 500 mA are only 2 uV
 * and 55 uV, in the noise. The state chart still sees smaller currents: the MCU reads CC3 in Sleep. */
#define AFE_DM_SLEEP_CURRENT  (0x9248u) /* TRM 13.4.2.1: Sleep Current, I2, mA           */
#define AFE_DM_WAKE_CURRENT   (0x924Bu) /* TRM 13.4.2.3: Wake Comparator Current, I2, mA */
#define AFE_SLEEP_CURRENT_MA  (500u)    /* 55 uV  */
#define AFE_WAKE_CURRENT_MA   (1000u)   /* 110 uV */
#define AFE_DM_OPEN_WIRE_TIME (0x9314u) /* TRM 13.3.8.1: Cell Open-Wire Check Time, U1 (1 s/LSB)      */
/* An open cell input falls by one 3 ms, 55 uA pulse per check: 1 s (factory 5 s) drains it five times
 * faster, for 0.165 uA on average per cell (TRM 5.3.24). */
#define AFE_OPEN_WIRE_CHECK_S    (1u)
#define AFE_DM_BALANCE_CONFIG    (0x9335u) /* TRM 10.1 / 13.3: Balancing Configuration                            */
#define AFE_DM_BAL_MIN_CELL_TEMP (0x9336u) /* TRM 13.3: Min Cell Temp (-128 C so disabled TS1/3 don't block 1-6) */
#define AFE_DM_BAL_MAX_CELL_TEMP (0x9337u) /* TRM 13.3: Max Cell Temp (+127 C; host validates all 1-6 NTCs)       */
#define AFE_DM_BAL_MAX_INT_TEMP  (0x9338u) /* TRM 13.3: Max Internal Temp (70 C die thermal safeguard)            */
#define AFE_DM_BALANCE_INTERVAL  (0x9339u) /* TRM 10.1: Cell Balance Interval watchdog (20 s)                     */
#define AFE_DM_BAL_MAX_CELLS                                                                                           \
    (0x933Au) /* TRM 13.3: Max simultaneous non-adjacent cells (half the cells; die-temp guarded) */
/* When passive balancing is disabled, set CB_NO_CMD (0x10) with CB_SLEEP/CB_RLX/CB_CHG all 0. */
/* Enabled: 0x00 = host commands only, never in AFE SLEEP (CB_SLEEP 0: the host balances awake,
 * so an AFE in SLEEP stops at the end of its Cell Balance Interval). Disabled: 0x10 CB_NO_CMD. */
#define AFE_DM_BAL_CFG_VALUE    (BMS_PASSIVE_BALANCER_ENABLED ? 0x00u : 0x10u)
#define AFE_SUB_CB_ACTIVE_CELLS (0x0083u) /* TRM 10.1: Host-controlled passive balance mask     */
#define AFE_BAL_SETTLE_CYCLES   (3u)      /* Cycles required after valid preconditions          */
/* TRM 10.1: a CB_ACTIVE_CELLS write may take about 1 s to take effect. So while cells bleed, a new
 * or unchanged mask is written only every 5 s (well inside the 20 s Cell Balance Interval): without
 * this a few mV of noise swaps cells every 100 ms and may never let them bleed. A stop is immediate. */
#define AFE_BAL_REFRESH_TICKS (500u)
#define AFE_BAL_BUSY_TICKS    (110u)  /* that second: no other subcommand, the AFE may answer busy */
#define AFE_BAL_CONFIRM_TICKS (250u)  /* read back what the AFE really balances, once a write */
#define AFE_SAFETY_REJECTS    (2u)    /* doubtful safety reads ignored in a row; each is read again in 100 ms */
#define AFE_SSA_COV           (0x08u) /* Safety Status A bit 3                              */
#define AFE_BAL_TS1_MIN_DC    (100)   /* 10.0 degC minimum NTC temperature for balancing    */
#define AFE_BAL_TS1_MAX_DC    (600)   /* 60.0 degC maximum NTC temperature for balancing    */
#define AFE_BAL_CHART_STANDBY (0u)

#define AFE_PROT_A_COV_CUV (0x0Cu) /* COV | CUV: alarms only, no FETs here */
#define AFE_PROT_A_CURRENT (0x7Cu) /* the same with OCC, OCD1 and OCD2 (current build). Never SCD (0x80) */
/* The factory recovery limits need a load after OCC and a charger after OCD (200 mA the other way).
 * Here both end when the current is gone. Negative = discharging; the TRM gives mA. */
#define AFE_OCC_RECOVERY (500u)
#define AFE_OCD_RECOVERY ((uint16_t) - 3000)
/* OTINT (AFE die) only. Not OTC: it sees only TS1, takes a shorted TS1 for a hot one, and has one common
 * recovery time. bms_core.c checks all six thermistors with their own detect and recovery times. */
#define AFE_PROT_B_BITS (0x40u)
/* AFE die overtemperature, fixed: the TRM defaults, written so that they are read back too. */
#define AFE_OTINT_TRIP_C  (85u)
#define AFE_OTINT_DELAY_S (2u)
#define AFE_OTINT_CLEAR_C (80u)

/* Timing, in 10 ms ticks. */
#define AFE_TICKS_IO_TIMEOUT   (5u) /* one transaction: 50 ms */
#define AFE_TICKS_CANCEL_GRACE (2u) /* a cancel must call back by then */
#define AFE_TICKS_SUB_WAIT     (2u) /* >= 10 ms after a subcommand (TI: 2 ms) */
/* After a command or a RAM write: 2 ticks, so at least one whole 10 ms tick
 * (1 tick can end at once). TRM Table 9-2: SET_CFGUPDATE ~2000 us, EXIT ~1000 us,
 * REG12_CONTROL ~450 us, SLEEP_* ~500 us; SLUC701 and the old firmware wait 2 ms. */
#define AFE_TICKS_EXEC_WAIT (2u)
#define AFE_TICKS_CYCLE     (10u) /* measure every 100 ms */
/* Low power: poll every 2 s so load/charger wakeup from Sleep completes promptly. */
#define AFE_TICKS_CYCLE_LP    (200u)
#define AFE_TICKS_BACKOFF     (10u)   /* wait 100 ms after a failure */
#define AFE_SLOW_EVERY        (10u)   /* safety and die temperature: every 1 s */
#define AFE_ECHO_POLLS        (10u)   /* subcommand echo polls before giving up */
#define AFE_ECHO_POLLS_LONG   (60u)   /* slow subcommands (op data[1] = 1): ~600 ms */
#define AFE_CFG_POLLS         (20u)   /* CFGUPDATE polls (~200 ms) before giving up */
#define AFE_FAILS_TO_RECOVER  (3u)    /* timeouts/bus errors in a row */
#define AFE_CFG_ATTEMPTS      (3u)    /* then measure unverified, never loop in CONFIG_UPDATE */
#define AFE_TICKS_CFG_RETRY   (3000u) /* ... and try one more pass every 30 s                 */
#define AFE_TICKS_REG2_EXPIRY (500u)  /* a REG2 request not started in 5 s is dropped */
#define AFE_TICKS_REG2_SETTLE (20u)   /* 200 ms after a REG2 switch for J12 display rail/I2C settle */
#define AFE_TICKS_REG2_GRACE  (60u)   /* 600 ms grace absorbing J12 boot glitches on shared SDA/SCL */

#define AFE_REG2_REQ_NONE (0u) /* no REG2 request */
#define AFE_REG2_REQ_OFF  (1u) /* switch REG2 off */
#define AFE_REG2_REQ_ON   (2u) /* switch REG2 on */

#if BMS_AFE_OTP_PROVISION
/* Regulator OTP provisioning (bq76952_sm.h). TRM SLUUBY2B 3.2: OTP_WR_CHECK and
 * OTP_WRITE need FULLACCESS + CONFIG_UPDATE; byte 0 bit 7 = OK. */
#define AFE_SUB_OTP_WR_CHECK (0x00A0u)
#define AFE_SUB_OTP_WRITE    (0x00A1u)
#define AFE_DM_REG0_CONFIG   (0x9237u) /* REG0 Config, right after REG12 Config */
#define AFE_REG0_EN          (0x01u)
#define AFE_OTP_REG0_TARGET  (0x01u) /* REG0 preregulator on                         */
#define AFE_OTP_REG12_TARGET (0xCDu) /* REG1 3.3 V on; REG2 3.3 V code, off (RAM use) */
#define AFE_OTP_OK           (0x80u)
#define AFE_OP_RESUME        (0xA5u) /* SUB_READ data[0]: address already sent, poll the answer */
#define AFE_OTP_RESUMES      (5u)    /* OTP_WRITE answer polls after a failed read, never a resend */
#define AFE_OTP_READ_TRIES   (3u)    /* reads before anything is written */
#define AFE_OTP_EXIT_TRIES   (3u)    /* EXIT_CFGUPDATE attempts after a failure */
#endif

/*
 * Busy bus. TI's driver must never be started on a busy bus: in callback
 * mode it then returns BUS_BUSY but keeps that transaction at the head of
 * its queue and its lock, with no callback ever (SDK 9.23 I2C.c), so every
 * later transfer queues behind it. A busy bus can come from a line low while
 * the AFE board powers up, a glitch, or another master: J12 still carries
 * SDA/SCL, although the SOC indicator now uses the UART (user, 2026-12-03)
 * and nothing is connected there. The old firmware waited for the bus
 * (30 ms) and retried lost arbitration; the same here, in ticks.
 */
#define AFE_TICKS_BUS_FREE (3u) /* busy this long (30 ms) before a transfer: a line is held */
#define AFE_ARB_TRIES      (4u) /* lost arbitration: the same transfer up to 4 times */
#define AFE_RECOVER_PASSES (3u) /* BLE task passes (~1 s) a cancelled transfer may take to call back */

/* Bus clear (task context, driver closed). */
#define AFE_STUCK_US      (1000u) /* SDA low this long (us) = bus stuck */
#define AFE_CLEAR_HALF_US (5u)    /* half clock period: 100 kHz */
#define AFE_CLEAR_PULSES  (9u)    /* I2C recovery: up to 9 clocks */

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

/* Kinds of bus operation the engine runs (one at a time). */
typedef enum
{
    AFE_OP_DIRECT_READ = 0, /* read @len bytes from direct command @addr */
    AFE_OP_SUB_CMD,         /* command-only subcommand @addr */
    AFE_OP_SUB_READ,        /* subcommand or data-memory read, @len bytes */
    AFE_OP_RAM_WRITE,       /* data-memory write of @len (1..4) bytes */
    AFE_OP_WAIT_CFG,        /* poll Battery Status until CFGUPDATE == @data[0] */
    AFE_OP_DIRECT_WRITE     /* write @len (2) bytes to direct command @addr */
} Afe_OpKind;

/* One scripted bus operation. */
typedef struct
{
    uint8_t kind;    /* Afe_OpKind                                   */
    uint8_t len;     /* bytes to read (<= 32) or write (1..4)        */
    uint16_t addr;   /* direct command, subcommand or DM address     */
    uint8_t data[4]; /* write data, or the wanted CFGUPDATE value    */
} Afe_Op;

/* State of the running operation. */
typedef enum
{
    AFE_RUN_BUSY = 0, /* transfer or wait in progress */
    AFE_RUN_DONE,     /* finished, result in afe_rx   */
    AFE_RUN_FAILED    /* bus error, timeout, bad data */
} Afe_RunResult;

/* One data-memory setting written in CONFIG and read back in VERIFY. */
typedef struct
{
    uint16_t addr;         /* data memory address                      */
    uint8_t len;           /* 1, 2, or 4 bytes                         */
    uint8_t setting;       /* which user value, or AFE_FIXED           */
    uint16_t defaultValue; /* constant 8/16-bit value when AFE_FIXED   */
} Afe_Write;

_Static_assert(sizeof(Afe_Write) == 6u, "compact Afe_Write row");

/* Where a setting's value comes from. */
enum
{
    AFE_FIXED,       /* constant: defaultValue                 */
    AFE_CELL_MAP,    /* VCell Mode: used cell channels         */
    AFE_CUV_TRIP,    /* cell undervoltage threshold            */
    AFE_CUV_DELAY,   /* cell undervoltage delay                */
    AFE_CUV_HYST,    /* cell undervoltage recovery hysteresis  */
    AFE_COV_TRIP,    /* cell overvoltage threshold             */
    AFE_COV_DELAY,   /* cell overvoltage delay                 */
    AFE_COV_HYST,    /* cell overvoltage recovery hysteresis   */
    AFE_OTC_TRIP,    /* charge overtemperature threshold (C)   */
    AFE_OTC_DELAY,   /* charge overtemperature delay (s)       */
    AFE_OTC_RECOV,   /* charge overtemperature recovery (C)    */
    AFE_PROT_RECOV,  /* global protections recovery time (s)   */
    AFE_PROT_A_BITS, /* enabled protections A                  */
    AFE_OCC_TRIP,    /* charge overcurrent threshold           */
    AFE_OCC_DELAY,
    AFE_OCD1_TRIP, /* discharge overcurrent threshold        */
    AFE_OCD1_DELAY,
    AFE_OCD2_TRIP, /* fast discharge overcurrent threshold   */
    AFE_OCD2_DELAY,
    AFE_SETTING_COUNT /* count, for the value array             */
};

/* The register sequence is identical for CONFIG and VERIFY. Only the user-dependent
 * values occupy RAM. */
static const Afe_Write afe_writes[] = {
    /* Current sense (values from Afe_WriteValue): CC Gain and Capacity Gain for
     * BMS_AFE_SHUNT_UOHM, then USER_AMPS = 10 mA so CC3 Current reaches +-327 A. */
    {AFE_DM_CC_GAIN, 4u, AFE_FIXED, 0u},
    {AFE_DM_CAP_GAIN, 4u, AFE_FIXED, 0u},
    {AFE_DM_DA_CONFIG, 1u, AFE_FIXED, 0u},
    {AFE_DM_CC3_SAMPLES, 1u, AFE_FIXED, AFE_CC3_SAMPLES},
#if BMS_PACK_GAIN_CAL_ENABLED
    {AFE_DM_PACK_GAIN, 2u, AFE_FIXED, 0u}, /* PACK pin gain (Afe_WriteValue) */
#endif
    {AFE_DM_POWER_CONFIG, 2u, AFE_FIXED, AFE_DM_POWER_CFG_VALUE}, /* CB_LOOP_SLOW=1 (half-speed scan) */
    {AFE_DM_SLEEP_CURRENT, 2u, AFE_FIXED, AFE_SLEEP_CURRENT_MA},
    {AFE_DM_WAKE_CURRENT, 2u, AFE_FIXED, AFE_WAKE_CURRENT_MA},
    {AFE_DM_VCELL_MODE, 2u, AFE_CELL_MAP, 0u},       /* used cells                   */
    {AFE_DM_PROT_A, 1u, AFE_PROT_A_BITS, 0u},        /* COV, CUV; overcurrent in the current build */
    {AFE_DM_PROT_B, 1u, AFE_FIXED, AFE_PROT_B_BITS}, /* die OT: an alarm only, bms_core.c drives DIO23 */
    {AFE_DM_PROT_C, 1u, AFE_FIXED, 0u},              /* none                         */
    {AFE_DM_CUV_THRESHOLD, 1u, AFE_CUV_TRIP, 0u},    /* user                         */
    {AFE_DM_CUV_DELAY, 2u, AFE_CUV_DELAY, 0u},       /* user                         */
    {AFE_DM_CUV_HYST, 1u, AFE_CUV_HYST, 0u},         /* user                         */
    {AFE_DM_COV_THRESHOLD, 1u, AFE_COV_TRIP, 0u},    /* user                         */
    {AFE_DM_COV_DELAY, 2u, AFE_COV_DELAY, 0u},       /* user                         */
    {AFE_DM_COV_HYST, 1u, AFE_COV_HYST, 0u},         /* user                         */
    {AFE_DM_OCC_THRESHOLD, 1u, AFE_OCC_TRIP, 0u},    /* user                         */
    {AFE_DM_OCC_DELAY, 1u, AFE_OCC_DELAY, 0u},       /* user                         */
    {AFE_DM_OCC_RECOVERY, 2u, AFE_FIXED, AFE_OCC_RECOVERY},
    {AFE_DM_OCD1_THRESHOLD, 1u, AFE_OCD1_TRIP, 0u}, /* user                         */
    {AFE_DM_OCD1_DELAY, 1u, AFE_OCD1_DELAY, 0u},    /* user                         */
    {AFE_DM_OCD2_THRESHOLD, 1u, AFE_OCD2_TRIP, 0u}, /* user                         */
    {AFE_DM_OCD2_DELAY, 1u, AFE_OCD2_DELAY, 0u},    /* user                         */
    {AFE_DM_OCD_RECOVERY, 2u, AFE_FIXED, AFE_OCD_RECOVERY},
    {AFE_DM_OTC_THRESHOLD, 1u, AFE_OTC_TRIP, 0u},              /* user OT trip (1 degC/LSB)    */
    {AFE_DM_OTC_DELAY, 1u, AFE_OTC_DELAY, 0u},                 /* user OT delay (1 s/LSB)      */
    {AFE_DM_OTC_RECOVERY, 1u, AFE_OTC_RECOV, 0u},              /* user OT recovery (1 degC)    */
    {AFE_DM_OTINT_THRESHOLD, 1u, AFE_FIXED, AFE_OTINT_TRIP_C}, /* AFE die overtemperature      */
    {AFE_DM_OTINT_DELAY, 1u, AFE_FIXED, AFE_OTINT_DELAY_S},
    {AFE_DM_OTINT_RECOVERY, 1u, AFE_FIXED, AFE_OTINT_CLEAR_C},
    {AFE_DM_PROT_RECOVERY_TIME, 1u, AFE_PROT_RECOV, 0u},           /* global HW recovery time (s)  */
    {AFE_DM_SHUT_CELL_MV, 2u, AFE_FIXED, 0u},                      /* no cell-voltage shutdown     */
    {AFE_DM_SHUT_STACK, 2u, AFE_FIXED, 0u},                        /* no stack-voltage shutdown    */
    {AFE_DM_AUTO_SHUT_MIN, 1u, AFE_FIXED, 0u},                     /* no automatic shutdown        */
    {AFE_DM_OPEN_WIRE_TIME, 1u, AFE_FIXED, AFE_OPEN_WIRE_CHECK_S}, /* an open cell wire shows sooner  */
    {AFE_DM_BALANCE_CONFIG, 1u, AFE_FIXED, AFE_DM_BAL_CFG_VALUE},  /* 0x00 host only, awake; 0x10 CB_NO_CMD */
    {AFE_DM_BAL_MIN_CELL_TEMP, 1u, AFE_FIXED, 0x80u},              /* -128 C so disabled TS1/3 don't block 1-6 */
    {AFE_DM_BAL_MAX_CELL_TEMP, 1u, AFE_FIXED, 0x7Fu},              /* +127 C; host validates all enabled NTCs  */
    {AFE_DM_BAL_MAX_INT_TEMP, 1u, AFE_FIXED, 70u},                 /* 70 C internal die safety cutoff          */
    {AFE_DM_BALANCE_INTERVAL, 1u, AFE_FIXED, 20u},                 /* stop bleeding after 20 s without refresh */
    {AFE_DM_BAL_MAX_CELLS, 1u, AFE_FIXED, BMS_BOARD_BALANCE_MAX},  /* never two neighbours at once             */
    {0x92FCu, 1u, AFE_FIXED, 0x82u},                               /* ALERT open drain, active low */
    {0x92FDu, 1u, AFE_FIXED, 0x07u},                               /* TS1 */
    {0x92FEu, 1u, AFE_FIXED, BMS_BOARD_PIN_TS2},                   /* TS2: a thermistor on 14S, unused on 12S  */
    {0x92FFu, 1u, AFE_FIXED, 0x0Bu},                               /* TS3 */
    {0x92FAu, 1u, AFE_FIXED, 0x0Bu},                               /* CFETOFF */
    {0x92FBu, 1u, AFE_FIXED, 0x0Bu},                               /* DFETOFF */
    {0x9301u, 1u, AFE_FIXED, 0x0Bu},                               /* DCHG */
    {0x9302u, 1u, AFE_FIXED, BMS_BOARD_PIN_DDSG},                  /* DDSG: a thermistor on 12S, unused on 14S */
};

#define AFE_WRITE_COUNT (sizeof(afe_writes) / sizeof(afe_writes[0])) /* entries in afe_writes */

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static I2C_Handle afe_i2c;         /* TI I2C driver handle (NULL while closed)     */
static uint_least8_t afe_i2cIndex; /* CONFIG_I2C_BMS                                */
static void (*afe_wakeFn)(void);   /* posts the BMS SWI (bms_core.c)               */

/* The transaction is static: after a cancel TI still writes its status. */
static I2C_Transaction afe_txn;
/* Register, 16-bit address or 0x40 + up to 4 data bytes (max 5 bytes). */
static uint8_t afe_tx[8];
/* Read buffer: the longest read is the 32-byte cell burst (0x14..0x33, VC1..VC16)
 * or a subcommand response (data length <= 32, checked against the length byte). */
static uint8_t afe_rx[32];
static volatile bool afe_xferDone; /* set by the I2C callback                      */
static volatile bool afe_xferOk;   /* its result                                   */
static bool afe_xferPending;       /* a transfer belongs to the driver             */
static bool afe_cancelSent;        /* the transfer passed its deadline: cancelled  */
static uint32_t afe_xferDeadline;  /* tick by which it must finish (or the cancel) */
static bool afe_startWaiting;      /* the transfer in afe_tx waits to (re)start     */
static uint8_t afe_startTxLen;     /* its write length                              */
static uint8_t *afe_startRxBuf;    /* its read buffer                               */
static uint8_t afe_startRxLen;     /* its read length                               */
static uint32_t afe_busySince;     /* tick it first found the bus taken             */
static uint8_t afe_arbTries;       /* lost arbitrations of this transfer            */
static bool afe_driverWedged;      /* TI's driver took a BUS_BUSY: reopen it        */
static uint8_t afe_recoverPasses;  /* BLE task passes waiting for a cancel callback */

/* Operation runner. */
static Afe_Op afe_op;          /* the operation being run                      */
static uint8_t afe_phase;      /* its sub-step (see Afe_RunOp)                 */
static uint8_t afe_polls;      /* echo / CONFIG_UPDATE polls so far            */
static uint32_t afe_waitUntil; /* tick before which the next sub-step waits    */
static uint8_t afe_checksum;   /* subcommand response checksum (0x60, own buffer) */
static uint8_t afe_subLen;     /* subcommand response data bytes (0x61 - 4)    */

/* Sequencer. */
static BmsAfe_State afe_state;
/* Low nibble active, high nibble seen this boot; byte reads are atomic on M0+. */
static volatile uint8_t afe_faults;

/**
 * @brief Record AFE state fault bits for telemetry diagnostic frame 0xAA[15].
 *
 * @param[in] state  Current sequencer state (BACKOFF sets bit 0, RECOVER sets bit 1; high nibble latches per boot).
 */
static void Afe_RecordState(BmsAfe_State state)
{
    uint8_t active = (state == BMS_AFE_ST_BACKOFF) ? 1u : (state == BMS_AFE_ST_RECOVER ? 2u : 0u);
    afe_faults = (uint8_t)((afe_faults & 0xf0u) | active | (active << 4)); /* keep latched, set active */
}

/**
 * @brief Return the live and boot-latched AFE bus fault bitmask for telemetry 0xAA.
 *
 * @return Bit 0/1 = active BACKOFF/RECOVER; bits 4/5 = seen anytime since reset.
 */
uint8_t BmsAfe_FaultBits(void)
{
    return afe_faults;
}

static uint8_t afe_seq;            /* index of the next operation in the state's script */
static uint8_t afe_opActive;       /* 1 while an operation is running                  */
static uint32_t afe_nextCycle;     /* tick of the next measurement cycle               */
static uint32_t afe_backoffUntil;  /* BACKOFF ends at this tick                        */
static BmsAfe_State afe_backoffTo; /* state to retry after BACKOFF                     */
static uint8_t afe_failsInRow;     /* timeouts/bus errors in a row (3 -> RECOVER)      */
static uint8_t afe_slowCount;      /* cycles since the last slow cycle                 */
static bool afe_slowCycle;         /* this cycle also reads safety, temps, PF, alarm clear */

/* Low power: requested by the BLE task, taken at a cycle boundary. */
static volatile bool afe_lowPowerReq;
static bool afe_lowPower;
static uint8_t afe_cfgAttempts; /* failed CONFIG/VERIFY passes (3 -> exit only) */
static bool afe_exitOnly;       /* settings would not verify: only leave CONFIG_UPDATE */
static uint32_t afe_cfgRetryAt; /* tick of the next pass after giving up                 */

/* Settings to write, built from the thresholds. */
static uint16_t afe_values[AFE_SETTING_COUNT - 1];                   /* one per user setting (AFE_FIXED needs none) */
static uint16_t afe_writesCrc;                                       /* CRC of the thresholds they came from        */
static uint16_t afe_recoveryMs = 10000u;                             /* BQ76952 0x92AF Protections:Recovery:Time    */
static uint16_t afe_otDelayMs = 10000u;                              /* BQ76952 0x929B Protections:OTC:Delay        */
static uint16_t afe_shuntX10 = (uint16_t)(BMS_AFE_SHUNT_UOHM * 10u); /* requested shunt, 0.1 uOhm */
static uint16_t afe_writesShuntX10 = (uint16_t)(BMS_AFE_SHUNT_UOHM * 10u); /* shunt of afe_values */

#if BMS_PACK_GAIN_CAL_ENABLED
/* PACK pin calibration: the gain to write, and the raw counts measured on request. */
static uint16_t afe_packGain;              /* requested Pack Gain, 0 = factory trim     */
static uint16_t afe_writesPackGain;        /* Pack Gain of the table being written      */
static volatile uint16_t afe_packGainUsed; /* read back in VERIFY: the gain in use      */
static volatile uint8_t afe_packSamples;   /* count readings still to take              */
static volatile uint32_t afe_packCountSum; /* sum of BMS_AFE_PACK_CAL_SAMPLES readings  */
#endif

/* Staged by the BLE task; taken by the engine with interrupts off. */
static BmsThresholds afe_staged;
static volatile bool afe_stagedPending; /* new thresholds wait for a cycle boundary   */
static volatile bool afe_recovered;     /* the BLE task reopened the I2C driver        */

/* REG2: request written by the BLE task (with interrupts off), taken by the
 * engine. The engine stamps when it first sees a request, for the expiry. */
static volatile uint8_t afe_reg2Request;
/* Fault bits that rose or cleared, ORed by the engine, taken by the BLE task. */
static volatile uint32_t afe_faultEdges;
static volatile uint32_t afe_faultClearEdges;
static uint16_t afe_statusSeen;       /* reset, config and security bits of the last status read, unconfirmed */
static uint32_t afe_newEdges;         /* faults that rose or cleared in the cycle being read: handed out   */
static uint32_t afe_newClears;        /* only with the finished cycle, so the log gets the readings of it  */
static uint8_t afe_safetyRejects;     /* doubtful safety reads in a row */
static uint8_t afe_pfSeen[4];         /* PF Status A..D of the slow cycle before */
static volatile bool afe_shutdownReq; /* switch the AFE off at the next cycle boundary */
static volatile bool afe_reg2Stamped; /* afe_reg2Since is valid for this request      */
static uint32_t afe_reg2Since;        /* tick the request was first seen (5 s expiry) */
static uint32_t afe_reg2GraceUntil;   /* settle grace deadline after a REG2 switch    */
static bool afe_reg2On;               /* the request being carried out */
static bool afe_reg2Settling;         /* true during post-REG2 shared-bus settle      */

#if BMS_AFE_OTP_PROVISION
/* Provisioning steps, in order (the >= / <= comparisons in Afe_OtpFailed rely on it). */
enum
{
    AFE_OTP_STEP_STATUS = 0, /* Battery Status: POR, CONFIG_UPDATE, security */
    AFE_OTP_STEP_READ,       /* REG12 + REG0 Config as found                 */
    AFE_OTP_STEP_ENTER,      /* SET_CFGUPDATE                                */
    AFE_OTP_STEP_WAIT_IN,    /* CFGUPDATE = 1                                */
    AFE_OTP_STEP_REG0,       /* REG0 Config RAM write                        */
    AFE_OTP_STEP_REG12,      /* REG12 Config RAM write                       */
    AFE_OTP_STEP_VERIFY,     /* read both back                               */
    AFE_OTP_STEP_CHECK,      /* OTP_WR_CHECK                                 */
    AFE_OTP_STEP_WRITE,      /* OTP_WRITE (burn image only)                  */
    AFE_OTP_STEP_WRITE_POLL, /* its answer again, never a resend             */
    AFE_OTP_STEP_EXIT,       /* EXIT_CFGUPDATE                               */
    AFE_OTP_STEP_WAIT_OUT,   /* CFGUPDATE = 0                                */
    AFE_OTP_STEP_LIVE,       /* REG12_CONTROL 0xCD: REG1 on now              */
    AFE_OTP_STEP_DONE
};

static BmsAfe_OtpReport afe_otp; /* SWI writes; BmsAfe_GetOtpReport copies with interrupts off */
static uint8_t afe_otpStep;      /* next step                                                  */
static bool afe_otpRan;          /* run at least once this boot                                */
static bool afe_otpPorCleared;   /* a Battery Status read showed POR = 0 since the last run    */
static uint8_t afe_otpResumes, afe_otpReadTries, afe_otpExitTries;
#endif

static BmsAfe_Reading *afe_published; /* the core's copy: a completed cycle goes there */
static BmsAfe_Reading afe_work;       /* being filled by the current cycle      */
static uint8_t afe_daConfig;          /* captured at probe, preserve all non-current settings */
static uint8_t afe_stackUnitMv = 10u; /* DA Configuration default (centivolts) */

/*============================================================================*/
/*                              SMALL HELPERS                                 */
/*============================================================================*/

/**
 * @brief Decode a 2-byte little-endian unsigned word from an I2C receive buffer.
 *
 * @param[in] bytes  Pointer to 2-byte little-endian buffer from BQ76952.
 *
 * @return 16-bit unsigned integer value.
 */
static uint16_t Afe_U16(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

/**
 * @brief Decode a raw coulomb counter value: 32-bit little-endian, 24 bits of data.
 *
 * The AFE sign-extends bit 23 into the top byte (TRM 4.3); this extends it
 * again so the value does not depend on the top byte.
 *
 * @param[in] bytes  Pointer to 4-byte little-endian buffer from BQ76952.
 *
 * @return Signed ADC counts.
 */
static int32_t Afe_CcCounts(const uint8_t *bytes)
{
    uint32_t raw = (uint32_t)Afe_U16(bytes) | ((uint32_t)bytes[2] << 16);

    if ((raw & 0x00800000u) != 0u) /* negative: discharge */
    {
        return -(int32_t)(0x01000000u - raw);
    }

    return (int32_t)raw;
}

/**
 * @brief Wrap-safe signed comparison testing whether @p tick has reached @p when.
 *
 * @param[in] tick  Current engine tick count.
 * @param[in] when  Target deadline tick.
 *
 * @return true if @p tick is at or past @p when.
 */
static bool Afe_Reached(uint32_t tick, uint32_t when)
{
    return ((int32_t)(tick - when) >= 0);
}

/**
 * @brief Saturate a computed threshold register value into [@p low, @p high].
 *
 * @param[in] value  Computed 32-bit scaled setting.
 * @param[in] low    Minimum allowed register byte.
 * @param[in] high   Maximum allowed register byte.
 *
 * @return Clamped 8-bit register value.
 */
static uint8_t Afe_Clamp(uint32_t value, uint8_t low, uint8_t high)
{
    if (value < low)
    {
        return low;
    }

    if (value > high)
    {
        return high;
    }

    return (uint8_t)value;
}

/**
 * @brief Read CC2340 SysTimer 1 us free-running counter for I2C bus clear bit-banging.
 *
 * @return Current microsecond timestamp (task context only while MCU is awake).
 */
static uint32_t Afe_NowUs(void)
{
    return HWREG(SYSTIM_BASE + SYSTIM_O_TIME1U);
}

/**
 * @brief Busy-wait @p us microseconds using SysTimer during blocking 9-clock I2C bus recovery.
 *
 * @param[in] us  Delay duration in microseconds (half-clock period for 100 kHz clear).
 */
static void Afe_DelayUs(uint32_t us)
{
    uint32_t start = Afe_NowUs();

    while ((Afe_NowUs() - start) < us) /* wrap-safe difference */
    {
    }
}

/**
 * @brief Mark a failed REG2_CONTROL (0x0099) step without blind retry.
 *
 * If the checksum write phase (>= 2) already went out on the wire, REG2 hardware
 * state is reported as UNKNOWN because the AFE may have committed the change.
 */
static void Afe_Reg2Failed(void)
{
    if (afe_state != BMS_AFE_ST_REG2) /* not a REG2 failure */
    {
        return;
    }

    afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_COMM_ERROR;

    /* Phase >= 2 = checksum/length write: if it reached the AFE, the command ran. */
    if ((afe_op.kind == (uint8_t)AFE_OP_RAM_WRITE) && (afe_op.addr == AFE_SUB_REG12_CONTROL) && (afe_phase >= 2u))
    {
        afe_work.reg2Live = (uint8_t)BMS_AFE_REG2_LIVE_UNKNOWN;
    }
}

/**
 * @brief Update Battery Status shadow and track AFE reset reversion of REG2.
 *
 * @param[in] status  Newly read 16-bit BQ76952 Battery Status (0x12).
 */
static void Afe_SetBatteryStatus(uint16_t status)
{
    afe_work.batteryStatus = status;

#if BMS_AFE_OTP_PROVISION
    if ((status & AFE_BATT_POR) == 0u) /* a later POR = 1 means the AFE was power-cycled */
    {
        afe_otpPorCleared = true;
    }
#endif

    /* POR set: the AFE reset since; REG2 is back at its power-up setting. */
    if (((status & AFE_BATT_POR) != 0u) && (afe_work.reg2Live != (uint8_t)BMS_AFE_REG2_LIVE_POWER_UP))
    {
        afe_work.reg2Live = (uint8_t)BMS_AFE_REG2_LIVE_POWER_UP;
        afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_REVERTED;
    }
}

/*============================================================================*/
/*                          SETTINGS FROM THRESHOLDS                          */
/*============================================================================*/

/**
 * @brief Return IEEE-754 little-endian bit pattern for a 32-bit float setting (CC/Capacity Gain).
 *
 * @param[in] value  Calibration float computed from BMS_AFE_SHUNT_UOHM.
 *
 * @return Unsigned 32-bit raw memory representation matching BQ76952 Data Memory order.
 */
static uint32_t Afe_FloatBits(float value)
{
    uint32_t bits;

    (void)memcpy(&bits, &value, sizeof(bits)); /* IEEE-754 binary32, little-endian like the AFE */

    return bits;
}

/**
 * @brief Resolve the byte payload written for row @p write in afe_writes[].
 *
 * @param[in] write  Descriptor from afe_writes[] pointing to DM address and setting source.
 *
 * @return 32-bit little-endian encoded value for CONFIG write / VERIFY comparison.
 */
static uint32_t Afe_WriteValue(const Afe_Write *write)
{
    if (write->addr == AFE_DM_CC_GAIN) /* the shunt, TRM 13.2.2.1 */
    {
        return Afe_FloatBits(AFE_CC_GAIN_X10 / (float)afe_writesShuntX10);
    }

    if (write->addr == AFE_DM_CAP_GAIN) /* TRM 13.2.2.2 */
    {
        float ccGain = AFE_CC_GAIN_X10 / (float)afe_writesShuntX10;
        return Afe_FloatBits(ccGain * AFE_CAP_GAIN_FACTOR);
    }

#if BMS_PACK_GAIN_CAL_ENABLED
    if (write->addr == AFE_DM_PACK_GAIN) /* TRM 13.2.1.17 */
    {
        return afe_writesPackGain;
    }
#endif

    if (write->addr == AFE_DM_DA_CONFIG) /* keep the other bits (stack units); 10 mA userA: +-327 A */
    {
        return (uint32_t)((afe_daConfig & (uint8_t)~AFE_DA_USER_AMPS_MASK) | AFE_DA_USER_AMPS_10MA);
    }

    return write->setting == AFE_FIXED ? write->defaultValue : afe_values[write->setting - 1u];
}

/**
 * @brief Overcurrent threshold code: 2 mV steps across the shunt, 18 A at 110 uOhm.
 *
 * Rounded up, so the AFE never trips below the limit; bms_core checks the exact limit on CC3.
 */
static uint16_t Afe_OverCurrentCode(uint16_t trip10mA, uint16_t shuntX10, uint32_t max)
{
    return Afe_Clamp((((uint32_t)trip10mA * shuntX10) + 1999999u) / 2000000u, 2u, max);
}

/** @brief Overcurrent delay code, TRM 13.6.4.2: 3.3 ms units with a 6.6 ms offset (1 = 10 ms). */
static uint16_t Afe_OverCurrentDelay(uint16_t delayMs)
{
    uint32_t steps = (((uint32_t)delayMs * 10u) + 16u) / 33u;

    return Afe_Clamp((steps <= 3u) ? 1u : (steps - 2u), 1u, 127u);
}

/**
 * @brief Encode engineering thresholds and timing into BQ76952 DM register values.
 */
static void Afe_EncodeThresholds(const BmsThresholds *t, uint16_t otDelayMs, uint16_t recoveryMs, uint16_t shuntX10,
                                 uint16_t valuesOut[AFE_SETTING_COUNT - 1u])
{
    /* Round HW COV up / CUV down so 50.6 mV steps never false-trip early; bms_core enforces exact 1 mV trip/recovery. */
    uint32_t cuv = ((uint32_t)t->cuvTripMv * 10u) / 506u;                              /* floor 50.6 mV step   */
    uint32_t cov = ((uint32_t)t->covTripMv * 10u + 505u) / 506u;                       /* ceil 50.6 mV step    */
    uint32_t cuvHyst = (((uint32_t)t->cuvClearMv - t->cuvTripMv) * 10u + 505u) / 506u; /* rounded up           */
    uint32_t covHyst = (((uint32_t)t->covTripMv - t->covClearMv) * 10u + 505u) / 506u; /* rounded up           */
    /* TRM 13.6.1.2: 3.3 ms units with a 6.6 ms offset (1 = 10 ms); 0 disables. */
    uint32_t cuvSteps = ((uint32_t)t->cuvDelayMs * 10u + 16u) / 33u;
    uint32_t covSteps = ((uint32_t)t->covDelayMs * 10u + 16u) / 33u;
    uint16_t cuvDelay = (uint16_t)((cuvSteps <= 3u) ? 1u : ((cuvSteps - 2u > 2047u) ? 2047u : (cuvSteps - 2u)));
    uint16_t covDelay = (uint16_t)((covSteps <= 3u) ? 1u : ((covSteps - 2u > 2047u) ? 2047u : (covSteps - 2u)));

    /* BQ76952 Protections:OTC uses signed whole-degC (I1) and 1 s delay; Recovery is 1 s/LSB. */
    int32_t otTripC = (t->otTripDc >= 0) ? ((t->otTripDc + 5) / 10) : ((t->otTripDc - 5) / 10);
    int32_t otRecC = (t->otClearDc >= 0) ? ((t->otClearDc + 5) / 10) : ((t->otClearDc - 5) / 10);

    if (otRecC >= otTripC)
    {
        otRecC = otTripC - 1;
    }

    valuesOut[AFE_CELL_MAP - 1u] = t->cellMap;               /* Vcell Mode 0x9304                   */
    valuesOut[AFE_CUV_TRIP - 1u] = Afe_Clamp(cuv, 20u, 80u); /* TRM range 20..80 (1.01..4.05 V)     */
    valuesOut[AFE_CUV_DELAY - 1u] = cuvDelay;
    valuesOut[AFE_CUV_HYST - 1u] = Afe_Clamp(cuvHyst, 2u, 20u); /* TRM range 2..20                     */
    valuesOut[AFE_COV_TRIP - 1u] = Afe_Clamp(cov, 20u, 110u);   /* TRM range 20..110 (1.01..5.57 V)    */
    valuesOut[AFE_COV_DELAY - 1u] = covDelay;
    valuesOut[AFE_COV_HYST - 1u] = Afe_Clamp(covHyst, 2u, 20u);
    valuesOut[AFE_OTC_TRIP - 1u] = (uint8_t)(int8_t)otTripC;
    valuesOut[AFE_OTC_DELAY - 1u] = Afe_Clamp(((uint32_t)otDelayMs + 500u) / 1000u, 0u, 255u);
    valuesOut[AFE_OTC_RECOV - 1u] = (uint8_t)(int8_t)otRecC;
    valuesOut[AFE_PROT_RECOV - 1u] = Afe_Clamp(((uint32_t)recoveryMs + 500u) / 1000u, 0u, 255u);
    valuesOut[AFE_PROT_A_BITS - 1u] = BMS_CURRENT_SENSING ? AFE_PROT_A_CURRENT : AFE_PROT_A_COV_CUV;
    valuesOut[AFE_OCC_TRIP - 1u] = Afe_OverCurrentCode(t->occTrip10mA, shuntX10, 62u);
    valuesOut[AFE_OCC_DELAY - 1u] = Afe_OverCurrentDelay(t->occDelayMs);
    valuesOut[AFE_OCD1_TRIP - 1u] = Afe_OverCurrentCode(t->ocd1Trip10mA, shuntX10, 100u);
    valuesOut[AFE_OCD1_DELAY - 1u] = Afe_OverCurrentDelay(t->ocd1DelayMs);
    valuesOut[AFE_OCD2_TRIP - 1u] = Afe_OverCurrentCode(t->ocd2Trip10mA, shuntX10, 100u);
    valuesOut[AFE_OCD2_DELAY - 1u] = Afe_OverCurrentDelay(t->ocd2DelayMs);
}

/**
 * @brief Convert BmsThresholds engineering limits (mV, ms) into BQ76952 data-memory codes.
 *
 * @param[in] t  Validated threshold struct from BmsAfe_Open() or BmsAfe_RequestConfig().
 */
static void Afe_BuildWrites(const BmsThresholds *t)
{
    uint16_t otDelayMs;
    uint16_t recoveryMs;
    uintptr_t key = HwiP_disable();

    otDelayMs = afe_otDelayMs;
    recoveryMs = afe_recoveryMs;
    afe_writesShuntX10 = afe_shuntX10; /* CC/Capacity Gain comes from this shunt snapshot */
#if BMS_PACK_GAIN_CAL_ENABLED
    afe_writesPackGain = afe_packGain;
#endif
    HwiP_restore(key);

    Afe_EncodeThresholds(t, otDelayMs, recoveryMs, afe_writesShuntX10, afe_values);
    afe_work.cellMap = t->cellMap;        /* reported with each reading                    */
    afe_work.ntcMeasured = false;         /* NTC values count only after this config is verified */
    afe_writesCrc = BmsThresholds_Crc(t); /* reported as "applied" after VERIFY            */
}

/**
 * @brief Wake the AFE SWI engine after the BLE task changes a staged setting.
 */
static void Afe_NotifyStagedChange(bool changed)
{
    if ((changed == true) && (afe_wakeFn != NULL))
    {
        afe_wakeFn();
    }
}

/**
 * @brief Store the effective current-sense shunt (0.1 uOhm); out-of-range values are ignored.
 *
 * BmsAfe_Open builds the initial register table before saved NVM config arrives in
 * BmsTelemetry_Start, so a changed shunt marks afe_stagedPending to rebuild before CONFIG.
 */
void BmsAfe_SetShunt(uint16_t shuntUohmX10)
{
    bool changed = false;
    uintptr_t key;

    if ((shuntUohmX10 < BMS_AFE_SHUNT_X10_MIN) || (shuntUohmX10 > BMS_AFE_SHUNT_X10_MAX))
    {
        return; /* never divide by zero or write a nonsense gain */
    }

    key = HwiP_disable();

    if (shuntUohmX10 != afe_shuntX10)
    {
        afe_shuntX10 = shuntUohmX10;
        afe_stagedPending = true;
        changed = true;
    }

    HwiP_restore(key);
    Afe_NotifyStagedChange(changed);
}

#if BMS_PACK_GAIN_CAL_ENABLED
/**
 * @brief Store the PACK pin gain (0 = factory trim); a change rebuilds the register table.
 */
void BmsAfe_SetPackGain(uint16_t gain)
{
    bool changed;
    uintptr_t key = HwiP_disable();

    changed = (gain != afe_packGain);
    if (changed == true)
    {
        afe_packGain = gain;
        afe_stagedPending = true;
    }

    HwiP_restore(key);
    Afe_NotifyStagedChange(changed);
}

uint16_t BmsAfe_PackGainUsed(void)
{
    return afe_packGainUsed;
}

/**
 * @brief Start averaging the raw PACK pin counts, one reading per fast cycle (about 2 s).
 *
 * Only on request: normal monitoring never depends on READ_CAL1.
 */
bool BmsAfe_StartPackCal(void)
{
    if (((afe_work.configFlags & BMS_AFE_CFG_VERIFIED) == 0u) || (afe_lowPower == true))
    {
        return false; /* sealed or not set up (READ_CAL1 and the gain are refused), or asleep */
    }

    afe_packSamples = 0u; /* the engine leaves the sum alone from here */
    afe_packCountSum = 0u;
    afe_packSamples = BMS_AFE_PACK_CAL_SAMPLES;

    return true;
}

/**
 * @brief Gain that makes the averaged counts read @p refMv (TRM 4.10: 65536 x V[cV] / counts).
 *
 * @return BMS_AFE_PACK_CAL_BUSY while measuring, _DONE with @p gain and @p counts set, or
 *         _FAILED (a bus error dropped the request, or the result is not plausible).
 */
BmsAfe_PackCal BmsAfe_PackCalResult(uint16_t refMv, uint16_t *gain, uint16_t *counts)
{
    uint32_t used = afe_packGainUsed;
    uint32_t sum;
    uint64_t value;

    if (afe_packSamples != 0u)
    {
        return BMS_AFE_PACK_CAL_BUSY;
    }

    sum = afe_packCountSum; /* only now: the engine interrupts this task */

    if (sum == 0u)
    {
        return BMS_AFE_PACK_CAL_FAILED;
    }

    *counts = (uint16_t)(sum / BMS_AFE_PACK_CAL_SAMPLES);
    value = (((uint64_t)refMv * (65536u * BMS_AFE_PACK_CAL_SAMPLES / 2u)) + (((uint64_t)sum * 5u) / 2u)) /
            ((uint64_t)sum * 5u); /* mV to cV: / 10 */

    /* The AFE answers with the gain it uses now (0 if it does not tell): stay within 10 %. */
    if ((value == 0u) || (value > 0xFFFFu) ||
        ((used != 0u) && (((value * 10u) < (used * 9u)) || ((value * 10u) > (used * 11u)))))
    {
        return BMS_AFE_PACK_CAL_FAILED;
    }

    *gain = (uint16_t)value;

    return BMS_AFE_PACK_CAL_DONE;
}

#endif
/**
 * @brief Return the effective shunt in whole micro-ohms used for the active gain table.
 */
uint16_t BmsAfe_ShuntUohm(void)
{
    uintptr_t key = HwiP_disable();
    uint16_t shuntX10 = afe_writesShuntX10;
    HwiP_restore(key);

    return (uint16_t)((shuntX10 + 5u) / 10u);
}

/**
 * @brief Store global hardware recovery time (0x92AF, ms) and OTC delay (0x929B, ms).
 *
 * BmsAfe_Open built the settings from defaults; the saved configuration arrives
 * afterwards (BmsTelemetry_Start), so a changed value queues a rebuild from the
 * last thresholds (afe_staged), taken before the first CONFIG pass if still pending.
 */
void BmsAfe_SetTiming(uint16_t recoveryMs, uint16_t otDelayMs)
{
    bool changed = false;
    uintptr_t key = HwiP_disable();

    if ((recoveryMs != afe_recoveryMs) || (otDelayMs != afe_otDelayMs))
    {
        afe_recoveryMs = recoveryMs;
        afe_otDelayMs = otDelayMs;
        afe_stagedPending = true;
        changed = true;
    }

    HwiP_restore(key);
    Afe_NotifyStagedChange(changed);
}

/*============================================================================*/
/*                              I2C TRANSPORT                                 */
/*============================================================================*/

/**
 * @brief Non-blocking I2C completion ISR callback: latches result and posts BMS SWI.
 *
 * @param[in] handle       TI I2C driver handle (single CONFIG_I2C_BMS instance).
 * @param[in] transaction  Completed I2C_Transaction descriptor (always &afe_txn).
 * @param[in] ok           True if ACKed without bus error; false on NACK/arb loss/cancel.
 */
static void Afe_I2cCallback(I2C_Handle handle, I2C_Transaction *transaction, bool ok)
{
    (void)handle;      /* one driver instance */
    (void)transaction; /* always afe_txn      */

    afe_xferOk = ok;
    afe_xferDone = true; /* last: the engine reads afe_xferOk after seeing this */

    if (afe_wakeFn != NULL) /* run the engine now, not at the next 10 ms tick */
    {
        afe_wakeFn();
    }
}

/**
 * @brief Open TI I2C driver at 100 kHz in non-blocking callback mode for BQ76952 access.
 *
 * @return Opened I2C_Handle or NULL on driver open failure.
 */
static I2C_Handle Afe_OpenDriver(void)
{
    I2C_Params params;

    I2C_Params_init(&params);
    params.bitRate = I2C_100kHz;
    params.transferMode = I2C_MODE_CALLBACK; /* I2C_transfer returns at once */
    params.transferCallbackFxn = Afe_I2cCallback;

    return I2C_open(afe_i2cIndex, &params);
}

static void Afe_BusClear(void); /* bus recovery, defined with BmsAfe_Recover */

/**
 * @brief Sample hardware I2C controller busy bit before issuing a transfer.
 *
 * @return true if bus is currently claimed (or driver handle is closed); false when idle.
 */
static bool Afe_BusBusy(void)
{
#if AFE_HW_BUS_PROBE
    const I2CLPF3_HWAttrs *hw; /* I2C0 base address */

    if (afe_i2c == NULL) /* closed (never while measuring): treat as taken */
    {
        return true;
    }

    hw = (const I2CLPF3_HWAttrs *)afe_i2c->hwAttrs;

    return I2CControllerBusBusy(hw->baseAddr);
#else
    return Test_I2cBusBusy();
#endif
}

/**
 * @brief Start or retry an asynchronous I2C transfer in afe_tx[] once the bus is free.
 *
 * @param[in]  tick   Current SWI engine tick count (10 ms resolution).
 * @param[in]  txLen  Number of transmit bytes staged in afe_tx[].
 * @param[out] rxBuf  Destination buffer for read bytes (NULL for write-only).
 * @param[in]  rxLen  Number of bytes to read back.
 *
 * @return AFE_RUN_BUSY while queued or waiting for bus free, AFE_RUN_FAILED on bus lock/error.
 */
static Afe_RunResult Afe_Start(uint32_t tick, uint8_t txLen, uint8_t *rxBuf, uint8_t rxLen)
{
    int_fast16_t started; /* driver's answer */

    if (afe_startWaiting == false) /* a new transfer, not a retry of the one waiting */
    {
        afe_startTxLen = txLen;
        afe_startRxBuf = rxBuf;
        afe_startRxLen = rxLen;
        afe_busySince = tick;
        afe_arbTries = 0u;
    }

    afe_startWaiting = false;

    if (Afe_BusBusy() == true) /* never hand TI's driver a busy bus */
    {
        if (Afe_Reached(tick, afe_busySince + AFE_TICKS_BUS_FREE) == true) /* 30 ms: a line is held */
        {
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_BUS;

            return AFE_RUN_FAILED;
        }

        afe_startWaiting = true; /* the same transfer on the next tick */

        return AFE_RUN_BUSY;
    }

    (void)memset(&afe_txn, 0, sizeof(afe_txn));
    afe_txn.targetAddress = AFE_I2C_ADDRESS; /* 0x08 */
    afe_txn.writeBuf = afe_tx;
    afe_txn.writeCount = txLen; /* <= 5 = sizeof(afe_tx)  */
    afe_txn.readBuf = rxBuf;    /* afe_rx, or afe_checksum for the 0x60 read */
    afe_txn.readCount = rxLen;  /* <= 32 = sizeof(afe_rx) */

    afe_xferDone = false;
    afe_xferOk = false;
    afe_cancelSent = false;
    afe_xferDeadline = tick + AFE_TICKS_IO_TIMEOUT; /* 50 ms: 32 bytes take ~3 ms at 100 kHz */

    started = I2C_transferTimeout(afe_i2c, &afe_txn, SemaphoreP_NO_WAIT); /* callback mode: returns at once */

    if (started == I2C_STATUS_SUCCESS) /* on the wire; the callback reports the end */
    {
        afe_xferPending = true;

        return AFE_RUN_BUSY;
    }

    afe_work.lastError = (uint8_t)BMS_AFE_ERR_BUS;

    if (started == I2C_STATUS_BUS_BUSY)
    {
        /* The other master started between the check and our START. TI's
         * driver now holds this dead transaction and its lock: only a close
         * and reopen frees it (the lines themselves are fine). */
        afe_driverWedged = true;
    }

    return AFE_RUN_FAILED;
}

/**
 * @brief Poll an in-flight asynchronous I2C transaction and handle timeouts/arbitration retries.
 *
 * Checks ISR completion flags, retries lost arbitration, maps NACK/bus errors to
 * BmsAfe_Error, and issues I2C_cancel() after 50 ms (escalating to RECOVER if cancel hangs).
 *
 * @param[in] tick  Current SWI engine tick count.
 *
 * @return AFE_RUN_DONE on ACKed completion, AFE_RUN_FAILED on permanent error, else AFE_RUN_BUSY.
 */
static Afe_RunResult Afe_Poll(uint32_t tick)
{
    if (afe_xferDone == true) /* the driver called back */
    {
        afe_xferPending = false; /* the transaction is ours again */

        if ((afe_xferOk == true) && (afe_txn.status == I2C_STATUS_SUCCESS))
        {
            return AFE_RUN_DONE;
        }

        /* Lost arbitration: the other master won the address phase and has
         * the bus; ours never reached the AFE (no other master talks to
         * 0x08), so the same transfer is repeated, not counted as a failure. */
        if ((afe_txn.status == I2C_STATUS_ARB_LOST) && (afe_cancelSent == false) &&
            ((afe_arbTries + 1u) < AFE_ARB_TRIES))
        {
            afe_arbTries++;
            afe_busySince = tick;    /* a fresh 30 ms for the bus to come free */
            afe_startWaiting = true; /* Afe_RunOp restarts it on the next tick */

            return AFE_RUN_BUSY;
        }

        if ((afe_txn.status == I2C_STATUS_ADDR_NACK) || (afe_txn.status == I2C_STATUS_DATA_NACK)) /* AFE said no */
        {
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_NACK;
        }
        else if (afe_cancelSent == true) /* we cancelled it after its deadline */
        {
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_TIMEOUT;
        }
        else /* arbitration lost, bus busy, other driver error */
        {
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_BUS;
        }

        return AFE_RUN_FAILED;
    }

    if ((afe_cancelSent == false) && (Afe_Reached(tick, afe_xferDeadline) == true)) /* 50 ms passed */
    {
        afe_cancelSent = true;
        afe_xferDeadline = tick + AFE_TICKS_CANCEL_GRACE;
        I2C_cancel(afe_i2c); /* the driver sends STOP and calls back */
    }
    else if ((afe_cancelSent == true) &&
             (Afe_Reached(tick, afe_xferDeadline) == true)) /* the cancel never called back */
    {
        /* The transaction still belongs to the driver until its callback. */
        afe_work.lastError = (uint8_t)BMS_AFE_ERR_TIMEOUT;

        if (afe_work.readsFailed < UINT32_MAX) /* saturating count */
        {
            afe_work.readsFailed++;
        }

        Afe_Reg2Failed();
        Afe_RecordState(BMS_AFE_ST_RECOVER);
        afe_state = BMS_AFE_ST_RECOVER; /* the BLE task clears the bus and reopens the driver */
        afe_work.state = (uint8_t)BMS_AFE_ST_RECOVER;
        afe_recovered = false;
    }
    else
    {
        /* Still in flight. */
    }

    return AFE_RUN_BUSY;
}

/*============================================================================*/
/*                              OPERATION RUNNER                              */
/*============================================================================*/

/**
 * @brief Initialize operation state to start running @p op from sub-step 0.
 *
 * @param[in] op  Script operation descriptor populated by Probe/Config/Cycle/Otp.
 */
static void Afe_Begin(const Afe_Op *op)
{
    afe_op = *op;
    afe_phase = 0u;
    afe_polls = 0u;
    afe_opActive = 1u;
    afe_startWaiting = false; /* nothing of a previous operation is retried */

#if BMS_AFE_OTP_PROVISION
    /* The subcommand was written before (OTP_WRITE): only poll for its answer. */
    if ((op->kind == (uint8_t)AFE_OP_SUB_READ) && (op->data[0] == AFE_OP_RESUME))
    {
        afe_phase = 1u; /* afe_waitUntil has passed: the echo is read at once */
    }
#endif
}

/**
 * @brief Start an asynchronous AFE read into afe_rx[].
 *
 * @param[in] tick   Current 10 ms engine tick.
 * @param[in] txLen  Transmit byte count already staged in afe_tx[].
 * @param[in] rxLen  Receive byte count expected into afe_rx[].
 *
 * @return AFE_RUN_BUSY while in flight, or AFE_RUN_FAILED on bus refusal.
 */
static Afe_RunResult Afe_StartOrFail(uint32_t tick, uint8_t txLen, uint8_t rxLen)
{
    return Afe_Start(tick, txLen, afe_rx, rxLen);
}

/**
 * @brief Populate afe_tx[0..2] with 0x3E and little-endian 16-bit subcommand/DM address.
 *
 * @return Fixed TX header byte count (3).
 */
static uint8_t Afe_FillSubcommand(void)
{
    afe_tx[0] = AFE_CMD_SUBCMD;              /* 0x3E: subcommand / data-memory address register */
    afe_tx[1] = (uint8_t)afe_op.addr;        /* address low                                      */
    afe_tx[2] = (uint8_t)(afe_op.addr >> 8); /* address high                                     */

    return 3u;
}

/**
 * @brief Execute one step of the non-blocking BQ76952 register/subcommand/RAM protocol.
 *
 * Drives direct reads/writes, subcommand waits/echo/checksum verification, and
 * CFGUPDATE polling using at most one asynchronous I2C transfer per SWI wakeup.
 *
 * @param[in] tick  Current 10 ms BMS tick from BmsAfe_Step().
 *
 * @return AFE_RUN_BUSY while transfer/wait continues, AFE_RUN_DONE on success, or AFE_RUN_FAILED.
 */
static Afe_RunResult Afe_RunOp(uint32_t tick)
{
    Afe_RunResult io; /* state of the transfer in flight */
    uint8_t sum;      /* subcommand checksum             */
    uint8_t index;

    if (afe_startWaiting == true) /* bus was taken or arbitration lost: the same transfer again */
    {
        return Afe_Start(tick, afe_startTxLen, afe_startRxBuf, afe_startRxLen);
    }

    if (afe_xferPending == true) /* a transfer is out: did it finish? */
    {
        io = Afe_Poll(tick);

        if (io != AFE_RUN_DONE) /* still busy, or failed */
        {
            return io;
        }

        /* A transfer finished: act on it. */
        switch (afe_op.kind)
        {
            case AFE_OP_DIRECT_READ: /* one transfer: done */
            case AFE_OP_DIRECT_WRITE:
                return AFE_RUN_DONE;

            case AFE_OP_SUB_CMD: /* command written: let the AFE execute it (>= 10 ms, TRM: <= 2 ms) */
                afe_phase = 1u;
                afe_waitUntil = tick + AFE_TICKS_EXEC_WAIT;
                break;

            case AFE_OP_RAM_WRITE:
                if (afe_phase == 0u) /* 0x3E/0x3F address written: write data at 0x40 next */
                {
                    afe_phase = 1u;
                    afe_waitUntil = tick + AFE_TICKS_EXEC_WAIT;
                }
                else if (afe_phase == 1u) /* 0x40 data written: write checksum and length at 0x60 next */
                {
                    afe_phase = 2u;
                    afe_waitUntil = tick + AFE_TICKS_EXEC_WAIT;
                }
                else /* 0x60 checksum/length written: wait for AFE commit */
                {
                    afe_phase = 3u;
                    afe_waitUntil = tick + AFE_TICKS_EXEC_WAIT;
                }

                break;

            case AFE_OP_WAIT_CFG: /* Battery Status read: is CFGUPDATE as wanted (data[0])? */
                if ((((Afe_U16(afe_rx) & AFE_BATT_CFGUPDATE) != 0u) ? 1u : 0u) == afe_op.data[0])
                {
                    return AFE_RUN_DONE;
                }

                if (++afe_polls >= AFE_CFG_POLLS) /* 20 polls, ~200 ms: give up */
                {
                    afe_work.lastError = (uint8_t)BMS_AFE_ERR_CFG_MODE;

                    return AFE_RUN_FAILED;
                }

                afe_waitUntil = tick + 1u; /* poll again next tick */
                afe_phase = 1u;
                break;

            /* Phases: 0 write address, 1 wait, 2 read echo, 3 read length (0x61),
             * 4 read data (0x40), 5 read checksum (0x60). Length and checksum are
             * read alone, as the old firmware did: a combined 0x60/0x61 read makes
             * the AFE advance a data-memory response to its next 32-byte block, so
             * every data-memory read (DA Configuration, verify) failed its checksum. */
            case AFE_OP_SUB_READ:
            default:
                if (afe_phase == 0u) /* address written: wait before polling the echo */
                {
                    afe_phase = 1u;
                    afe_waitUntil = tick + AFE_TICKS_SUB_WAIT;
                }
                else if (afe_phase == 2u) /* echo read from 0x3E */
                {
                    if (Afe_U16(afe_rx) == afe_op.addr) /* the AFE has the response ready */
                    {
                        afe_phase = 3u; /* echo matches: read the length */
                    }
                    else if (++afe_polls >= ((afe_op.data[1] != 0u) ? AFE_ECHO_POLLS_LONG : AFE_ECHO_POLLS))
                    /* 0xFFFF (busy) 10 times (60 for a slow subcommand): give up */
                    {
                        afe_work.lastError = (uint8_t)BMS_AFE_ERR_ECHO;

                        return AFE_RUN_FAILED;
                    }
                    else /* still busy: poll again next tick */
                    {
                        afe_phase = 1u;
                        afe_waitUntil = tick + 1u;
                    }
                }
                else if (afe_phase == 3u) /* 0x61 length read */
                {
                    /* At least the bytes asked for, at most 32 data bytes (36 - 4): the
                     * data read must fit afe_rx[32]. Length counts 0x3E, 0x3F, 0x60
                     * and 0x61 too (TRM 3.2). */
                    if ((afe_rx[0] < (uint8_t)(4u + afe_op.len)) || (afe_rx[0] > 36u))
                    {
                        afe_work.lastError = (uint8_t)BMS_AFE_ERR_CHECKSUM;

                        return AFE_RUN_FAILED;
                    }

                    afe_subLen = (uint8_t)(afe_rx[0] - 4u);
                    afe_phase = 4u; /* the data next */
                }
                else if (afe_phase == 4u) /* data read from 0x40 into afe_rx */
                {
                    afe_phase = 5u; /* the checksum next, into its own byte */
                }
                else /* phase 5: 0x60 checksum read into afe_checksum; check the data */
                {
                    sum = (uint8_t)((uint8_t)afe_op.addr + (uint8_t)(afe_op.addr >> 8)); /* address bytes ...  */

                    for (index = 0u; index < afe_subLen; index++) /* ... plus every data byte  */
                    {
                        sum = (uint8_t)(sum + afe_rx[index]);
                    }

                    sum = (uint8_t)~sum; /* TRM 3.2: one's complement of the 8-bit sum */

                    if (sum != afe_checksum) /* corrupted or mixed-up response */
                    {
                        afe_work.lastError = (uint8_t)BMS_AFE_ERR_CHECKSUM;

                        return AFE_RUN_FAILED;
                    }

                    return AFE_RUN_DONE;
                }

                break;
        }
    }

    /* Nothing in flight (or a sub-step just finished): start the next
     * transaction now, or keep waiting where the protocol needs a pause. */
    switch (afe_op.kind)
    {
        case AFE_OP_DIRECT_READ: /* [register] then read len bytes (<= 32) */
            afe_tx[0] = (uint8_t)afe_op.addr;

            return Afe_StartOrFail(tick, 1u, afe_op.len);

        case AFE_OP_DIRECT_WRITE: /* [register, lo, hi]: 3 bytes */
            afe_tx[0] = (uint8_t)afe_op.addr;
            afe_tx[1] = afe_op.data[0];
            afe_tx[2] = afe_op.data[1];

            return Afe_StartOrFail(tick, 3u, 0u);

        case AFE_OP_SUB_CMD:
            if (afe_phase == 0u) /* [0x3E, lo, hi] */
            {
                return Afe_StartOrFail(tick, Afe_FillSubcommand(), 0u);
            }

            return (Afe_Reached(tick, afe_waitUntil) == true) ? AFE_RUN_DONE : AFE_RUN_BUSY; /* execution wait */

        case AFE_OP_RAM_WRITE:
            if (afe_phase == 0u) /* [0x3E, lo, hi] */
            {
                return Afe_StartOrFail(tick, Afe_FillSubcommand(), 0u);
            }

            if (afe_phase == 1u) /* [0x40, data0..dataN] */
            {
                if (Afe_Reached(tick, afe_waitUntil) == false) /* >= 10 ms after the 0x3E write */
                {
                    return AFE_RUN_BUSY;
                }

                afe_tx[0] = AFE_CMD_DATA;
                (void)memcpy(&afe_tx[1], afe_op.data, afe_op.len);

                return Afe_StartOrFail(tick, (uint8_t)(1u + afe_op.len), 0u);
            }

            if (afe_phase == 2u) /* [0x60, ~sum, 4 + len]: commits the RAM write */
            {
                if (Afe_Reached(tick, afe_waitUntil) == false) /* >= 10 ms after the 0x40 write */
                {
                    return AFE_RUN_BUSY;
                }

                sum = (uint8_t)((uint8_t)afe_op.addr + (uint8_t)(afe_op.addr >> 8));
                for (index = 0u; index < afe_op.len; index++)
                {
                    sum = (uint8_t)(sum + afe_op.data[index]);
                }

                afe_tx[0] = AFE_CMD_CHECKSUM;
                afe_tx[1] = (uint8_t)(~sum);            /* one's complement checksum             */
                afe_tx[2] = (uint8_t)(4u + afe_op.len); /* length incl. 0x3E/0x3F and 0x60/0x61 */

                return Afe_StartOrFail(tick, 3u, 0u);
            }

            return (Afe_Reached(tick, afe_waitUntil) == true) ? AFE_RUN_DONE : AFE_RUN_BUSY; /* phase 3: commit wait */

        case AFE_OP_WAIT_CFG:
            if ((afe_phase == 1u) && (Afe_Reached(tick, afe_waitUntil) == false)) /* between polls */
            {
                return AFE_RUN_BUSY;
            }

            afe_tx[0] = AFE_CMD_BATTERY_STATUS; /* read 2 bytes of 0x12 */

            return Afe_StartOrFail(tick, 1u, 2u);

        case AFE_OP_SUB_READ:
        default:
            if (afe_phase == 0u) /* [0x3E, lo, hi] */
            {
                return Afe_StartOrFail(tick, Afe_FillSubcommand(), 0u);
            }

            if (afe_phase == 1u) /* after the wait: read the 2-byte echo at 0x3E */
            {
                if (Afe_Reached(tick, afe_waitUntil) == false)
                {
                    return AFE_RUN_BUSY;
                }

                afe_phase = 2u;
                afe_tx[0] = AFE_CMD_SUBCMD;

                return Afe_StartOrFail(tick, 1u, 2u);
            }

            if (afe_phase == 3u) /* read the length (0x61) alone */
            {
                afe_tx[0] = AFE_CMD_LENGTH;

                return Afe_StartOrFail(tick, 1u, 1u);
            }

            if (afe_phase == 4u) /* the data at 0x40, length checked <= 32 */
            {
                afe_tx[0] = AFE_CMD_DATA;

                return Afe_StartOrFail(tick, 1u, afe_subLen);
            }

            afe_tx[0] = AFE_CMD_CHECKSUM; /* phase 5: the checksum (0x60) alone, kept apart from the data */

            return Afe_Start(tick, 1u, &afe_checksum, 1u);
    }
}

/*============================================================================*/
/*                                 SCRIPTS                                    */
/*============================================================================*/

/**
 * @brief Zero-initialize and populate one Afe_Op bus script step descriptor.
 *
 * @param[out] op    Target operation struct to initialize.
 * @param[in]  kind  Transfer protocol kind (direct read, subcommand read/cmd, RAM write, wait).
 * @param[in]  addr  BQ76952 direct register (8-bit) or subcommand/data-memory address (16-bit).
 * @param[in]  len   Payload byte count to read or write.
 */
static void Afe_Set(Afe_Op *op, Afe_OpKind kind, uint16_t addr, uint8_t len)
{
    (void)memset(op, 0, sizeof(*op)); /* data[] and counters start at zero         */
    op->kind = (uint8_t)kind;         /* how Afe_RunOp drives it                    */
    op->addr = addr;                  /* register or subcommand/data-memory address */
    op->len = len;                    /* bytes read or written                      */
}

/**
 * @brief PROBE script step generator: verify BQ76952 presence, security state, and stack units.
 *
 * @param[in]  index  Step index (0 = Battery Status, 1 = Device Number, 2 = DA_CONFIG if unsealed).
 * @param[out] op     Populated Afe_Op descriptor for this step.
 *
 * @return true if @p op is populated; false when PROBE sequence completes.
 */
static bool Afe_ProbeOp(uint8_t index, Afe_Op *op)
{
    switch (index)
    {
        case 0u: /* Battery Status (0x12), 2 bytes: security, CFGUPDATE, POR */
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_BATTERY_STATUS, 2u);

            return true;
        case 1u: /* DEVICE_NUMBER (0x0001), 2 bytes: 0x7695 for a BQ76952 */
            Afe_Set(op, AFE_OP_SUB_READ, AFE_SUB_DEVICE_NUMBER, 2u);

            return true;
        case 2u:
            /* Stack voltage units; configuration cannot be read when SEALED. */
            if ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) == AFE_BATT_SEC_SEALED) /* keep the default */
            {
                afe_work.currentUnit = 0u; /* userA scale unavailable */
                return false;
            }

            Afe_Set(op, AFE_OP_SUB_READ, AFE_DM_DA_CONFIG, 1u); /* DA Configuration, 1 byte (user units) */

            return true;
        default: /* end of the script */
            return false;
    }
}

/**
 * @brief CONFIG script step generator: enter CONFIG_UPDATE, write DM table, and exit cleanly.
 *
 * When @c afe_exitOnly is set after repeated verification failures, only EXIT_CFGUPDATE
 * and its wait run so hardware protections are never left paused.
 *
 * @param[in]  index  Sequential operation index within the CONFIG script.
 * @param[out] op     Populated Afe_Op descriptor for Afe_Begin().
 *
 * @return true if @p op is populated; false past the final wait-for-exit step.
 */
static bool Afe_ConfigOp(uint8_t index, Afe_Op *op)
{
    uint8_t writes = AFE_WRITE_COUNT; /* data memory writes between enter and exit */

    if (afe_exitOnly == true) /* just leave CONFIG_UPDATE mode */
    {
        if (index == 0u) /* SET_CFGUPDATE exit (0x0092) */
        {
            Afe_Set(op, AFE_OP_SUB_CMD, AFE_SUB_CONFIG_EXIT, 0u);

            return true;
        }

        if (index == 1u) /* wait for CFGUPDATE = 0 */
        {
            Afe_Set(op, AFE_OP_WAIT_CFG, AFE_CMD_BATTERY_STATUS, 2u);
            op->data[0] = 0u; /* wanted CFGUPDATE value */

            return true;
        }

        return false; /* exit done */
    }

    if (index == 0u) /* SET_CFGUPDATE enter (0x0090) */
    {
        Afe_Set(op, AFE_OP_SUB_CMD, AFE_SUB_CONFIG_ENTER, 0u);

        return true;
    }

    if (index == 1u) /* wait for CFGUPDATE = 1 before writing */
    {
        Afe_Set(op, AFE_OP_WAIT_CFG, AFE_CMD_BATTERY_STATUS, 2u);
        op->data[0] = 1u; /* wanted CFGUPDATE value */

        return true;
    }

    if (index < (uint8_t)(2u + writes)) /* indexes 2 .. 1 + writes: one data memory write each */
    {
        const Afe_Write *write = &afe_writes[index - 2u]; /* index - 2 < AFE_WRITE_COUNT */

        Afe_Set(op, AFE_OP_RAM_WRITE, write->addr, write->len);
        uint32_t value = Afe_WriteValue(write);
        memcpy(op->data, &value, write->len); /* CC2340 is little-endian */

        return true;
    }

    if (index == (uint8_t)(2u + writes)) /* EXIT_CFGUPDATE (0x0092) */
    {
        Afe_Set(op, AFE_OP_SUB_CMD, AFE_SUB_CONFIG_EXIT, 0u);

        return true;
    }

    if (index == (uint8_t)(3u + writes)) /* wait for CFGUPDATE = 0: protections running again */
    {
        Afe_Set(op, AFE_OP_WAIT_CFG, AFE_CMD_BATTERY_STATUS, 2u);
        op->data[0] = 0u; /* wanted CFGUPDATE value */

        return true;
    }

    return false; /* end of the script */
}

/**
 * @brief VERIFY script step generator: read back each written Data Memory setting.
 *
 * Results are compared byte-for-byte against expected staged thresholds in Afe_VerifyMatches().
 *
 * @param[in]  index  Write-table index (0 .. AFE_WRITE_COUNT - 1).
 * @param[out] op     Populated read-back operation.
 *
 * @return true while entries remain; false when all written DM locations are verified.
 */
static bool Afe_VerifyOp(uint8_t index, Afe_Op *op)
{
    if (index >= AFE_WRITE_COUNT) /* all read back */
    {
        return false;
    }

    Afe_Set(op, AFE_OP_SUB_READ, afe_writes[index].addr, afe_writes[index].len); /* 1, 2, or 4 bytes */

    return true;
}

/** @brief Host-controlled BQ76952 passive balancing state machine (TRM 10.1). */
typedef enum
{
    AFE_BAL_SM_IDLE = 0u,
    AFE_BAL_SM_WRITE_MASK,
    AFE_BAL_SM_READ
} Afe_BalAction_t;

static uint16_t afe_requestedBalance;
static uint16_t afe_issuedBalance;
static uint8_t afe_balanceSettle;
static bool afe_passiveOff;
static bool afe_checkPassiveOff;
static volatile uint16_t afe_balanceRead;  /* CB_ACTIVE_CELLS as the AFE last answered         */
static volatile bool afe_balanceReadValid; /* it answered since bleeding started               */
static bool afe_confirmDue;                /* not read back since the last nonzero write       */
static bool afe_confirming;                /* the read in flight is that one                   */
static uint32_t afe_balanceTick;
static uint32_t afe_lastBalanceWriteTick;

/**
 * @brief Check whether BQ76952 CB_ACTIVE_CELLS (0x0083) is verified off.
 *
 * Schedules a subcommand read if the off-state has not yet been confirmed.
 *
 * @return true when passive balancing is confirmed off on the AFE.
 */
bool BmsAfe_PassiveOff(void)
{
    afe_checkPassiveOff = (afe_passiveOff == false);
    return (afe_passiveOff == true) && (afe_issuedBalance == 0u);
}

/**
 * @brief Request a populated VC channel balancing bitmask from the core SWI.
 *
 * @param[in] mask  16-bit VC channel mask for CB_ACTIVE_CELLS (0 = stop).
 */
void BmsAfe_RequestBalance(uint16_t mask)
{
    afe_requestedBalance = mask;
}

bool BmsAfe_BalanceConfirmed(uint16_t *mask)
{
    *mask = afe_balanceRead;
    return afe_balanceReadValid;
}

static volatile uint8_t afe_ntcMask = BMS_AFE_NTC_ALL_MASK;

/**
 * @brief Update the 6-bit mask of enabled NTC channels checked before passive balancing.
 */
void BmsAfe_SetNtcMask(uint8_t enabledMask)
{
    afe_ntcMask = (uint8_t)(enabledMask & BMS_AFE_NTC_ALL_MASK);
}

/**
 * @brief Check TRM 10.1 / SLUAA81 safety preconditions for passive balancing.
 *
 * Ensures state allows balancing (awake only: chart Standby or application Storage; never in
 * low power, Charge or Discharge), samples & NTCs are fresh, AFE configuration is verified, zero
 * AFE faults/safety flags are active, and all configured thermistors (1..6 sensors) fall within
 * safe balancing temperature limits. A COV fault alone does not stop it: the AFE goes on bleeding
 * (TRM 10.1), its coarse hysteresis can hold the fault long after the core has recovered, and
 * bleeding is what brings the cell down. The core decides when a COV forbids balancing.
 *
 * @return true when all passive balancing safety preconditions pass.
 */
static bool Afe_IsBalanceEligible(void)
{
    uint8_t mask = afe_ntcMask;
    uint8_t ch;
    bool modeEligible;

    /* Awake only (AFE NORMAL mode): Storage, or chart Standby. Low power always writes 0x0000. */
    modeEligible = (afe_lowPower == false) &&
                   ((afe_work.storageActive == true) || (afe_work.model.batteryState == AFE_BAL_CHART_STANDBY));

    if ((modeEligible == false) || (afe_work.model.sampleValid == false) || (afe_work.ntcMeasured == false) ||
        ((afe_work.configFlags & BMS_AFE_CFG_VERIFIED) == 0u) ||
        ((afe_work.activeAfeFaults & ~BMS_FAULT_CELL_OV) != 0u) ||
        ((afe_work.safety[1] & (uint8_t)~AFE_SSA_COV) != 0u) || (afe_work.safety[3] != 0u) ||
        (afe_work.safety[5] != 0u) || (mask == 0u))
    {
        return false;
    }

    for (ch = 0u; ch < BMS_AFE_NTC_COUNT; ch++)
    {
        if ((mask & (uint8_t)(1u << ch)) != 0u)
        {
            if ((afe_work.ntcDc[ch] <= AFE_BAL_TS1_MIN_DC) || (afe_work.ntcDc[ch] >= AFE_BAL_TS1_MAX_DC))
            {
                return false;
            }
        }
    }

    return true;
}

/** @brief In the second after a balance write the AFE may answer other subcommands with busy. */
static bool Afe_BalanceBusy(void)
{
    return (afe_lastBalanceWriteTick != 0u) && ((afe_balanceTick - afe_lastBalanceWriteTick) < AFE_BAL_BUSY_TICKS);
}

/**
 * @brief Select the next CB_ACTIVE_CELLS (0x0083) subcommand operation for this cycle.
 *
 * Per TI SLUUBY2B Section 10.1 and SLUAA81, host-controlled balancing writes the
 * target VC mask via 0x0083 after 300 ms settle and refreshes before the 20 s interval expires.
 *
 * @param[out] op  Bus operation populated when an AFE transaction is needed.
 *
 * @return true if an I2C balancing operation was queued; false otherwise.
 */
static bool Afe_BalanceOp(Afe_Op *op)
{
    /* Whatever is asked for, only fitted cells ever bleed: never the shorted VC11..VC14 inputs. */
    uint16_t mask = afe_requestedBalance & afe_work.cellMap;
    Afe_BalAction_t action = AFE_BAL_SM_IDLE;
    uint32_t age = afe_balanceTick - afe_lastBalanceWriteTick;

    afe_confirming = false;

    /* Force stop (0x0000) immediately whenever disabled or thermal/state/fault guards fail. */
    if (!BMS_PASSIVE_BALANCER_ENABLED || (Afe_IsBalanceEligible() == false))
    {
        mask = 0u;
    }

    /* Apply 300 ms (3 fast cycles) debounce before turning on nonzero balancing channels. */
    if (mask == 0u)
    {
        afe_balanceSettle = 0u;
    }
    else if (afe_balanceSettle < AFE_BAL_SETTLE_CYCLES)
    {
        afe_balanceSettle++;
        mask = 0u;
    }

    /* Choose between verifying off-state readback, refreshing active mask, or idling. */
    if ((mask == 0u) && (afe_issuedBalance == 0u))
    {
        action = ((afe_checkPassiveOff == true) && (Afe_BalanceBusy() == false)) ? AFE_BAL_SM_READ : AFE_BAL_SM_IDLE;
    }
    else if ((mask != 0u) && (afe_issuedBalance != 0u) && (age < AFE_BAL_REFRESH_TICKS))
    {
        /* Running: leave it alone, except to read back once what really bleeds. */
        afe_confirming = (afe_confirmDue == true) && (age >= AFE_BAL_CONFIRM_TICKS);
        action = (afe_confirming == true) ? AFE_BAL_SM_READ : AFE_BAL_SM_IDLE;
    }
    else
    {
        action = AFE_BAL_SM_WRITE_MASK;
    }

    switch (action)
    {
        case AFE_BAL_SM_READ:
            /* CB_ACTIVE_CELLS (0x0083): verify it is off, or confirm what bleeds. */
            Afe_Set(op, AFE_OP_SUB_READ, AFE_SUB_CB_ACTIVE_CELLS, 2u);
            return true;

        case AFE_BAL_SM_WRITE_MASK:
            /* Issue little-endian VC channel mask write to 0x0083 and record write tick. */
            afe_passiveOff = false;
            afe_lastBalanceWriteTick = afe_balanceTick;
            afe_confirmDue = (mask != 0u);
            if (mask == 0u)
            {
                afe_balanceReadValid = false;
                afe_balanceRead = 0u;
            }
            Afe_Set(op, AFE_OP_RAM_WRITE, AFE_SUB_CB_ACTIVE_CELLS, 2u);
            op->data[0] = (uint8_t)mask;
            op->data[1] = (uint8_t)(mask >> 8);
            /* Retain prior nonzero bits on failure so the next cycle retries stop (0x0000). */
            afe_issuedBalance |= mask;
            return true;

        case AFE_BAL_SM_IDLE:
        default:
            return false;
    }
}

#if BMS_PACK_GAIN_CAL_ENABLED
/**
 * @brief PACK calibration reading, in place of the balance op of a fast cycle that has none.
 */
static bool Afe_PackCalOp(Afe_Op *op)
{
    if (afe_packSamples == 0u)
    {
        return false;
    }

    Afe_Set(op, AFE_OP_SUB_READ, AFE_SUB_READ_CAL1, AFE_READ_CAL1_LEN);

    return true;
}

#endif
/* CYCLE script: one measurement cycle (every 100 ms awake, 2 s in low power). */
/**
 * @brief Sequence each I2C operation inside one measurement cycle (BMS_AFE_ST_RUN).
 *
 * Fast cycles (every 100 ms awake) read Battery Status, 16 cells, stack voltage, Alarm Status,
 * and refresh passive balancing. Slow cycles (every 1 s / low power) also fetch Safety A/B/C,
 * die/NTC temperatures, PF Alert/Status, and DASTATUS5 max/min/sum statistics.
 *
 * @param[in]  index  Zero-based operation index in current RUN pass (afe_seq).
 * @param[out] op     Populated Afe_Op descriptor for Afe_Begin() / Afe_RunOp().
 *
 * @return true if @p op was populated; false when the RUN cycle script has finished.
 */
static bool Afe_CycleOp(uint8_t index, Afe_Op *op)
{
    switch (index)
    {
        case 0u: /* Battery Status: security, CFGUPDATE, POR, SLEEP */
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_BATTERY_STATUS, 2u);

            return true;
        case 1u: /* Cell 1..16 voltages (0x14..0x33): 16 x 2 bytes = 32, one burst */
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_CELL1, 32u);

            return true;
        case 2u: /* Stack (0x34) and PACK pin (0x36). The current is CC3, from DASTATUS5 (op 7). */
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_STACK, 4u);

            return true;
        case 3u: /* Alarm Status (0x62), 2 bytes */
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_ALARM_STATUS, 2u);

            return true;
        case 4u:
            if (afe_slowCycle == false)
            {
                /* Fast cycle: the passive balance mask (0x0083) is written, refreshed or
                 * stopped here, so the 3-cycle settle is 300 ms and a stop lands within
                 * 100 ms. The fast cycle ends after it (case 5 returns false). */
#if BMS_PACK_GAIN_CAL_ENABLED
                return Afe_BalanceOp(op) || Afe_PackCalOp(op);
#else
                return Afe_BalanceOp(op);
#endif
            }

            /* Safety Alert/Status A, B, C (0x02..0x07): 6 bytes */
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_SAFETY_ALERT_A, 6u);

            return true;
        case 5u:
            if (afe_slowCycle == true) /* Int temperature through DDSG */
            {
                Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_INT_TEMP, AFE_TEMP_BYTES);

                return true;
            }

            return false;
        case 6u:
            Afe_Set(op, AFE_OP_DIRECT_READ, 0x0Au, 8u); /* PF Alert/Status A..D */
            return true;                                /* reached only after the two slow-cycle reads */

        case 7u:
            /* DASTATUS5: the AFE's own max/min cell, for delta V,
             * and the CC3 current and its raw counts (the reply is the
             * whole 32-byte block; slow cycles only; readable when SEALED too). */
            if (Afe_BalanceBusy() == true)
            {
                /* The AFE is starting or ending a bleed: asked now it may only answer busy, the cycle would
                 * fail and the readings pause. The next slow cycle reads the block (1 s later). */
                Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_BATTERY_STATUS, 2u);
                return true;
            }
            Afe_Set(op, AFE_OP_SUB_READ, AFE_SUB_DASTATUS5, AFE_DASTATUS5_LEN);

            return true;

        case 8u:
            /* Alarm Status latches (TRM 12.2: Safety/PF flags with the default
             * mask 0xF800) and holds ALERT low until cleared by writing 1s.
             * Clear exactly what was read, so the next new fault gives a new
             * ALERT edge and ALERT is not held low (pull-up current). */
            if (afe_work.alarmStatus != 0u) /* something latched: write the same bits back */
            {
                Afe_Set(op, AFE_OP_DIRECT_WRITE, AFE_CMD_ALARM_STATUS, 2u);
                op->data[0] = (uint8_t)afe_work.alarmStatus;        /* low byte  */
                op->data[1] = (uint8_t)(afe_work.alarmStatus >> 8); /* high byte */

                return true;
            }

            /* No alarm acknowledgement needed; issue the balance command here. */
            return Afe_BalanceOp(op);
        case 9u:
            return afe_work.alarmStatus && Afe_BalanceOp(op);
        default: /* end of the script */
            return false;
    }
}

/**
 * @brief Sequence the live 5 V REG2 switch script (Battery Status -> REG12 Config -> REG12_CONTROL).
 *
 * Pre-flight checks refuse writes if sealed, CFGUPDATE open, REG1 off, or REG2 already in target state.
 *
 * @param[in]  index  Sequential step index within BMS_AFE_ST_REG2.
 * @param[out] op     Populated I2C operation for this step.
 *
 * @return true while script steps remain; false on completion or early refusal.
 */
static bool Afe_Reg2Op(uint8_t index, Afe_Op *op)
{
    uint16_t security; /* Battery Status security bits      */
    uint8_t config;    /* REG12 Config read from data memory */
    uint8_t value;     /* REG12_CONTROL byte to send         */

    if (index == 0u) /* fresh Battery Status: security and pending config */
    {
        Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_BATTERY_STATUS, 2u);

        return true;
    }

    if (index == 1u) /* Battery Status read: may we go on? */
    {
        security = (uint16_t)(afe_work.batteryStatus & AFE_BATT_SEC_MASK);

        if ((security != AFE_BATT_SEC_FULL) && (security != AFE_BATT_SEC_UNSEALED)) /* SEALED */
        {
            afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_NOT_UNSEALED;

            return false;
        }

        if ((afe_work.batteryStatus & (AFE_BATT_CFGUPDATE | AFE_BATT_POR)) != 0u) /* config mode or reset */
        {
            afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_CONFIG_PENDING;

            return false;
        }

        Afe_Set(op, AFE_OP_SUB_READ, AFE_DM_REG12_CONFIG, 1u); /* REG12 Config (0x9236), 1 byte */

        return true;
    }

    if (index == 2u) /* REG12 Config read: build the REG12_CONTROL byte */
    {
        config = afe_work.reg12Config;

        /* Allow 3.3 V REG1 or unprovisioned 0x00, but ALWAYS command REG1 ON at 3.3 V (never 0). */
        if (((config & AFE_REG1_MASK) != AFE_REG1_ON_3V3) && ((config & AFE_REG1_MASK) != 0u))
        {
            afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_REG1_UNEXPECTED;

            return false;
        }

        /* Only 3.3 V is ever sent; REG2 must not be on at another voltage. */
        if (((config & AFE_REG2_EN) != 0u) && ((config & AFE_REG2V_MASK) != AFE_REG2V_3V3))
        {
            afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_VOLTAGE;

            return false;
        }

        value = (uint8_t)(AFE_REG1_ON_3V3 | AFE_REG2V_3V3); /* REG1 always 3.3 V ON, REG2 voltage 3.3 V */

        if (afe_reg2On == true) /* turn REG2 on */
        {
            value = (uint8_t)(value | AFE_REG2_EN);
        }

        afe_work.reg12Sent = value;                               /* reported to the GUI          */
        Afe_Set(op, AFE_OP_RAM_WRITE, AFE_SUB_REG12_CONTROL, 1u); /* REG12_CONTROL (0x0098), 1 byte */
        op->data[0] = value;

        return true;
    }

    return false; /* end of the script */
}

/**
 * @brief Consume a pending BLE REG2 (5 V rail) toggle request from BmsAfe_RequestReg2().
 *
 * @param[in] tick  Current SWI engine tick used to discard requests older than 5 seconds.
 *
 * @return true when a valid REG2 on/off request is ready to execute; false if none or expired.
 */
static bool Afe_TakeReg2(uint32_t tick)
{
    uintptr_t key;   /* interrupt state                 */
    uint8_t request; /* the request taken (or NONE)    */

    key = HwiP_disable(); /* take and clear the request atomically (set from the BLE task) */
    request = afe_reg2Request;
    afe_reg2Request = AFE_REG2_REQ_NONE;
    HwiP_restore(key);

    afe_reg2Stamped = false; /* the next request gets a new time stamp */

    if (request == AFE_REG2_REQ_NONE) /* nothing asked */
    {
        return false;
    }

    if (Afe_Reached(tick, afe_reg2Since + AFE_TICKS_REG2_EXPIRY) == true) /* waited over 5 s: too stale */
    {
        afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_EXPIRED;

        return false;
    }

    afe_reg2On = (request == AFE_REG2_REQ_ON);            /* wanted state */
    afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_PENDING; /* until the script ends */

    return true;
}

/*============================================================================*/
/*                                SEQUENCER                                   */
/*============================================================================*/

/**
 * @brief Transition AFE sequencer to @p state and reset script index and wait flags.
 *
 * @param[in] state  Destination engine state (PROBE, CONFIG, VERIFY, RUN, REG2, RECOVER, BACKOFF).
 */
static void Afe_Enter(BmsAfe_State state)
{
    if ((state == BMS_AFE_ST_CONFIG) || (state == BMS_AFE_ST_PROBE)) /* temperatures not trusted until re-read */
    {
        afe_work.ntcMeasured = false;
    }

    if (state == BMS_AFE_ST_CONFIG) /* SET_CFGUPDATE clears CB_ACTIVE_CELLS in BQ76952 silicon (TRM 10.1) */
    {
        afe_issuedBalance = 0u;
        afe_passiveOff = true;
        afe_balanceSettle = 0u;
        afe_checkPassiveOff = false;
        afe_balanceReadValid = false;
        afe_balanceRead = 0u;
    }

    Afe_RecordState(state);
    afe_state = state;
    afe_seq = 0u;             /* script index */
    afe_opActive = 0u;        /* no operation loaded */
    afe_startWaiting = false; /* no transfer waits to start */
    afe_work.state = (uint8_t)state;
}

#if BMS_AFE_OTP_PROVISION
/*============================================================================*/
/*         REGULATOR OTP PROVISIONING - BMS_AFE_OTP_PROVISION IMAGES ONLY      */
/*============================================================================*/
/*
 * Port of the 6S tracker's BQ76952_otpProvisionRegulators (blocking) to this
 * engine: one bus operation per wake, sequenced by afe_otpStep, so a refusal
 * ends before anything is written and a failure after SET_CFGUPDATE still
 * leaves CONFIG_UPDATE. OTP_WRITE is sent at most once per boot: a failed
 * read while its answer is awaited only polls that answer again
 * (AFE_OP_RESUME). If that fails too the outcome is COMM_ERROR with
 * writeSent = 1: power-cycle the AFE and run again, ALREADY_DONE then means
 * it was burned.
 */

/**
 * @brief Initialize and enter the non-blocking OTP provisioning script for BMS_AFE_OTP_PROVISION builds.
 */
static void Afe_OtpStart(void)
{
    (void)memset(&afe_otp, 0, sizeof(afe_otp));
    afe_otp.mode = (uint8_t)BMS_AFE_OTP_PROVISION;
    afe_otp.outcome = (uint8_t)BMS_AFE_OTP_RUNNING;
    afe_otpStep = AFE_OTP_STEP_STATUS;
    afe_otpResumes = 0u;
    afe_otpReadTries = 0u;
    afe_otpExitTries = 0u;
    afe_otpPorCleared = false;
    Afe_Enter(BMS_AFE_ST_OTP);
}

/**
 * @brief Check whether a previously aborted OTP run can safely re-run after AFE power-cycle.
 *
 * Never re-runs if OTP_WRITE was already sent or regulators are held in an incompatible state.
 *
 * @return true if AFE was power-cycled cleanly and prior run made no irreversible write.
 */
static bool Afe_OtpRetry(void)
{
    uint8_t outcome = afe_otp.outcome;
    bool nothingBurned =
        (outcome == (uint8_t)BMS_AFE_OTP_NEED_POWER_CYCLE) || (outcome == (uint8_t)BMS_AFE_OTP_NOT_FULLACCESS) ||
        (outcome == (uint8_t)BMS_AFE_OTP_VERIFY_FAILED) || (outcome == (uint8_t)BMS_AFE_OTP_CHECK_FAILED) ||
        ((outcome == (uint8_t)BMS_AFE_OTP_COMM_ERROR) && (afe_otp.writeSent == 0u));

    return (afe_otpRan == true) && nothingBurned && (afe_otpPorCleared == true) &&
           ((afe_work.batteryStatus & AFE_BATT_POR) != 0u) && ((afe_work.batteryStatus & AFE_BATT_CFGUPDATE) == 0u);
}

/**
 * @brief Guard against overwriting an active regulator configuration differing from OTP target.
 *
 * @param[in] reg12  Live REG12 Config byte read from BQ76952 DM 0x9236.
 *
 * @return true if REG1 (different voltage) or REG2 is currently enabled and must not be disturbed.
 */
static bool Afe_OtpHeld(uint8_t reg12)
{
    bool reg1Other = ((reg12 & 0x01u) != 0u) && ((reg12 & AFE_REG1_MASK) != (AFE_OTP_REG12_TARGET & AFE_REG1_MASK));
    bool reg2On = (reg12 & AFE_REG2_EN) != 0u; /* the target leaves REG2 off */

    return reg1Other || reg2On;
}

/**
 * @brief Build the next I2C operation for the OTP provisioning step machine.
 *
 * @param[out] op  Populated Afe_Op descriptor for the current @c afe_otpStep.
 *
 * @return true if an operation is ready; false when provisioning reaches DONE.
 */
static bool Afe_OtpOp(Afe_Op *op)
{
    switch (afe_otpStep)
    {
        case AFE_OTP_STEP_STATUS:
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_BATTERY_STATUS, 2u);

            return true;
        case AFE_OTP_STEP_READ:
        case AFE_OTP_STEP_VERIFY: /* 2 bytes from 0x9236: REG12 Config, REG0 Config */
            Afe_Set(op, AFE_OP_SUB_READ, AFE_DM_REG12_CONFIG, 2u);

            return true;
        case AFE_OTP_STEP_ENTER:
            Afe_Set(op, AFE_OP_SUB_CMD, AFE_SUB_CONFIG_ENTER, 0u);

            return true;
        case AFE_OTP_STEP_WAIT_IN:
            Afe_Set(op, AFE_OP_WAIT_CFG, AFE_CMD_BATTERY_STATUS, 2u);
            op->data[0] = 1u;

            return true;
        case AFE_OTP_STEP_REG0: /* other REG0 bits kept as found */
            Afe_Set(op, AFE_OP_RAM_WRITE, AFE_DM_REG0_CONFIG, 1u);
            op->data[0] = (uint8_t)(afe_otp.reg0Before | AFE_OTP_REG0_TARGET);

            return true;
        case AFE_OTP_STEP_REG12:
            Afe_Set(op, AFE_OP_RAM_WRITE, AFE_DM_REG12_CONFIG, 1u);
            op->data[0] = AFE_OTP_REG12_TARGET;

            return true;
        case AFE_OTP_STEP_CHECK:
            Afe_Set(op, AFE_OP_SUB_READ, AFE_SUB_OTP_WR_CHECK, 1u);
            op->data[1] = 1u; /* slow subcommand: long echo wait */

            return true;
#if BMS_AFE_OTP_PROVISION == 2
        case AFE_OTP_STEP_WRITE: /* irreversible: reached only after every check */
        case AFE_OTP_STEP_WRITE_POLL:
            Afe_Set(op, AFE_OP_SUB_READ, AFE_SUB_OTP_WRITE, 1u);
            op->data[1] = 1u;

            if (afe_otpStep == AFE_OTP_STEP_WRITE_POLL)
            {
                op->data[0] = AFE_OP_RESUME; /* the answer only: never sent twice */
            }

            return true;
#endif
        case AFE_OTP_STEP_EXIT:
            Afe_Set(op, AFE_OP_SUB_CMD, AFE_SUB_CONFIG_EXIT, 0u);

            return true;
        case AFE_OTP_STEP_WAIT_OUT:
            Afe_Set(op, AFE_OP_WAIT_CFG, AFE_CMD_BATTERY_STATUS, 2u);
            op->data[0] = 0u;

            return true;
        case AFE_OTP_STEP_LIVE: /* the new power-up settings, live now: REG1 on, REG2 off */
            Afe_Set(op, AFE_OP_RAM_WRITE, AFE_SUB_REG12_CONTROL, 1u);
            op->data[0] = AFE_OTP_REG12_TARGET;

            return true;
        default: /* AFE_OTP_STEP_DONE */
            return false;
    }
}

/**
 * @brief Record OTP step results and advance or terminate the provisioning sequence.
 */
static void Afe_OtpAbsorb(void)
{
    uint16_t security;
    uint8_t i;

    switch (afe_otpStep)
    {
        case AFE_OTP_STEP_STATUS:
            Afe_SetBatteryStatus(Afe_U16(afe_rx));
            afe_otp.batteryStatus = afe_work.batteryStatus;
            security = (uint16_t)(afe_otp.batteryStatus & AFE_BATT_SEC_MASK);

            /* POR = 0 or CONFIG_UPDATE open: RAM may hold settings OTP_WRITE would also burn. */
            if (((afe_otp.batteryStatus & AFE_BATT_POR) == 0u) || ((afe_otp.batteryStatus & AFE_BATT_CFGUPDATE) != 0u))
            {
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_NEED_POWER_CYCLE;
                afe_otpStep = AFE_OTP_STEP_DONE;
            }
            else if ((security == AFE_BATT_SEC_SEALED) || (security == AFE_BATT_SEC_NOT_READY))
            {
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_NOT_FULLACCESS; /* data memory not readable */
                afe_otpStep = AFE_OTP_STEP_DONE;
            }
            else
            {
                afe_otpStep = AFE_OTP_STEP_READ;
            }

            break;

        case AFE_OTP_STEP_READ:
            afe_otp.reg12Before = afe_rx[0];
            afe_otp.reg0Before = afe_rx[1];
            afe_otp.reg12After = afe_rx[0];
            afe_otp.reg0After = afe_rx[1];

            if (((afe_otp.reg0Before & AFE_REG0_EN) != 0u) && (afe_otp.reg12Before == AFE_OTP_REG12_TARGET))
            {
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_ALREADY_DONE; /* a provisioned part: nothing to do */
                afe_otpStep = AFE_OTP_STEP_DONE;
            }
            else if ((afe_otp.batteryStatus & AFE_BATT_SEC_MASK) != AFE_BATT_SEC_FULL)
            {
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_NOT_FULLACCESS;
                afe_otpStep = AFE_OTP_STEP_DONE;
            }
            else if (Afe_OtpHeld(afe_otp.reg12Before) == true)
            {
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_REGULATOR_HELD;
                afe_otpStep = AFE_OTP_STEP_DONE;
            }
            else
            {
                afe_otpStep = AFE_OTP_STEP_ENTER;
            }

            break;

        case AFE_OTP_STEP_VERIFY:
            afe_otp.reg12After = afe_rx[0];
            afe_otp.reg0After = afe_rx[1];

            if (((afe_otp.reg0After & AFE_REG0_EN) == 0u) || (afe_otp.reg12After != AFE_OTP_REG12_TARGET))
            {
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_VERIFY_FAILED;
                afe_otpStep = AFE_OTP_STEP_EXIT;
            }
            else
            {
                afe_otpStep = AFE_OTP_STEP_CHECK;
            }

            break;

        case AFE_OTP_STEP_CHECK: /* FULLACCESS, BAT 10-12 V, <= 45 degC, OTP bits programmable */
            for (i = 0u; (i < 3u) && (i < afe_subLen); i++)
            {
                afe_otp.check[i] = afe_rx[i];
            }

            if (afe_otp.check[0] != AFE_OTP_OK)
            {
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_CHECK_FAILED;
                afe_otpStep = AFE_OTP_STEP_EXIT;
            }
            else
            {
#if BMS_AFE_OTP_PROVISION == 2
                afe_otpStep = AFE_OTP_STEP_WRITE;
#else
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_TRIAL_DONE;
                afe_otpStep = AFE_OTP_STEP_EXIT;
#endif
            }

            break;

        case AFE_OTP_STEP_WRITE:
        case AFE_OTP_STEP_WRITE_POLL:
            afe_otp.writeSent = 1u;

            for (i = 0u; (i < 3u) && (i < afe_subLen); i++)
            {
                afe_otp.write[i] = afe_rx[i];
            }

            afe_otp.outcome =
                (uint8_t)(((afe_otp.write[0] & AFE_OTP_OK) != 0u) ? BMS_AFE_OTP_BURNED : BMS_AFE_OTP_WRITE_FAILED);
            afe_otpStep = AFE_OTP_STEP_EXIT;
            break;

        case AFE_OTP_STEP_WAIT_OUT:
            afe_otp.exitOk = 1u;
            afe_otpStep = ((afe_otp.outcome == (uint8_t)BMS_AFE_OTP_TRIAL_DONE) ||
                           (afe_otp.outcome == (uint8_t)BMS_AFE_OTP_BURNED))
                              ? AFE_OTP_STEP_LIVE
                              : AFE_OTP_STEP_DONE;
            break;

        case AFE_OTP_STEP_LIVE:
            afe_otp.liveSent = 1u;
            afe_otpStep = AFE_OTP_STEP_DONE;
            break;

        default: /* ENTER, WAIT_IN, REG0, REG12, EXIT: on to the next step */
            afe_otpStep++;
            break;
    }
}

/**
 * @brief Handle bus failure during OTP provisioning without blindly resending OTP_WRITE.
 *
 * Re-polls write status if OTP_WRITE already hit the wire, retries early reads, and
 * always attempts EXIT_CFGUPDATE if the step had already entered CONFIG_UPDATE mode.
 *
 * @param[in] tick  Current SWI tick count (unused in current fault path).
 */
static void Afe_OtpFailed(uint32_t tick)
{
    bool writeOut = ((afe_otpStep == AFE_OTP_STEP_WRITE) && (afe_phase >= 1u)) ||
                    (afe_otpStep == AFE_OTP_STEP_WRITE_POLL); /* OTP_WRITE reached the AFE */

    if (writeOut == true)
    {
        afe_otp.writeSent = 1u;
    }

    if ((writeOut == true) && (afe_otpResumes < AFE_OTP_RESUMES))
    {
        afe_otpResumes++;
        afe_otpStep = AFE_OTP_STEP_WRITE_POLL; /* the AFE may not answer while it programs */
    }
    else if ((afe_otpStep <= AFE_OTP_STEP_READ) && (afe_otpReadTries < AFE_OTP_READ_TRIES))
    {
        afe_otpReadTries++;
        afe_otpStep = AFE_OTP_STEP_STATUS; /* nothing written yet: read again */
    }
    else
    {
        if (afe_otp.outcome == (uint8_t)BMS_AFE_OTP_RUNNING)
        {
            afe_otp.outcome = (uint8_t)BMS_AFE_OTP_COMM_ERROR;
        }

        if ((afe_otpStep >= AFE_OTP_STEP_ENTER) && (afe_otpStep <= AFE_OTP_STEP_WAIT_OUT)) /* maybe in CONFIG_UPDATE */
        {
            if (afe_otpExitTries < AFE_OTP_EXIT_TRIES)
            {
                afe_otpExitTries++;
                afe_otpStep = AFE_OTP_STEP_EXIT;
            }
            else
            {
                if (afe_otp.outcome == (uint8_t)BMS_AFE_OTP_TRIAL_DONE) /* never switched anything on */
                {
                    afe_otp.outcome = (uint8_t)BMS_AFE_OTP_COMM_ERROR;
                }

                afe_otpStep = AFE_OTP_STEP_DONE; /* RUN leaves a stuck CONFIG_UPDATE (exit only) */
            }
        }
        else
        {
            afe_otpStep = AFE_OTP_STEP_DONE; /* reads, or REG12_CONTROL after the exit */
        }
    }

    afe_backoffTo = BMS_AFE_ST_OTP; /* resumes at afe_otpStep */
    afe_backoffUntil = tick + AFE_TICKS_BACKOFF;
    Afe_Enter(BMS_AFE_ST_BACKOFF);
}

/**
 * @brief Copy latest OTP regulator provisioning diagnostic report under interrupt lock.
 *
 * @param[out] out  Caller report buffer (no-op if NULL).
 */
void BmsAfe_GetOtpReport(BmsAfe_OtpReport *out)
{
    uintptr_t key;

    if (out == NULL)
    {
        return;
    }

    key = HwiP_disable();
    *out = afe_otp;
    HwiP_restore(key);
}
#endif

/**
 * @brief Handle any failed AFE operation: track bus streaks, escalate to RECOVER, or schedule BACKOFF.
 *
 * @param[in] tick  Current SWI engine tick used to compute BACKOFF retry deadline.
 */
static void Afe_Fail(uint32_t tick)
{
    if (afe_work.readsFailed < 0xFFFFFFFFu) /* saturating count */
    {
        afe_work.readsFailed++;
    }

#if BMS_PACK_GAIN_CAL_ENABLED
    afe_packCountSum = 0u; /* a calibration in progress is dropped, never retried */
    afe_packSamples = 0u;
#endif
    afe_passiveOff = false;
    afe_balanceSettle = 0u;
    Afe_Reg2Failed(); /* a REG2 request in flight is reported failed */

    if ((afe_reg2Settling == true) && (Afe_Reached(tick, afe_reg2GraceUntil) == true))
    {
        afe_reg2Settling = false;
    }

    if ((afe_work.lastError == (uint8_t)BMS_AFE_ERR_TIMEOUT) || (afe_work.lastError == (uint8_t)BMS_AFE_ERR_BUS))
    {
        /* Absorb transient NACK/timeout glitches on shared J12 SDA/SCL right after REG2 switches. */
        if (afe_reg2Settling == true)
        {
            afe_failsInRow = 0u;
        }
        else
        {
            afe_failsInRow++; /* the bus or the AFE is not answering */
        }
    }
    else /* the AFE answered (bad data, verify mismatch): the bus is fine */
    {
        afe_failsInRow = 0u;
    }

    if (afe_state == BMS_AFE_ST_RECOVER) /* already handed over */
    {
        return; /* Afe_Poll already handed the driver to the BLE task */
    }

#if BMS_AFE_OTP_PROVISION
    if (afe_state == BMS_AFE_ST_OTP) /* its own rules: never a blind retry */
    {
        Afe_OtpFailed(tick);

        return;
    }
#endif

    /* 3 bus failures in a row, or TI's driver holding a dead BUS_BUSY
     * transaction (every later transfer would queue behind it): reopen it. */
    if ((afe_failsInRow >= AFE_FAILS_TO_RECOVER) || (afe_driverWedged == true))
    {
        afe_failsInRow = 0u;
        afe_recovered = false;
        Afe_Enter(BMS_AFE_ST_RECOVER);

        return;
    }

    if ((afe_state == BMS_AFE_ST_CONFIG) || (afe_state == BMS_AFE_ST_VERIFY)) /* configuration attempt failed */
    {
        afe_cfgAttempts++;

        if (afe_cfgAttempts >= AFE_CFG_ATTEMPTS) /* 3 failed passes: stop trying to write */
        {
            afe_exitOnly = true; /* next CONFIG pass only leaves CONFIG_UPDATE */
        }
    }

    /* A failed measurement just waits for the next cycle; setup steps restart. */
    afe_backoffTo = ((afe_state == BMS_AFE_ST_WAKE) || (afe_state == BMS_AFE_ST_REG2))
                        ? BMS_AFE_ST_RUN
                        : ((afe_state == BMS_AFE_ST_VERIFY) ? BMS_AFE_ST_CONFIG : afe_state);
    afe_backoffUntil = tick + AFE_TICKS_BACKOFF; /* wait before retrying */
    Afe_Enter(BMS_AFE_ST_BACKOFF);
}

#if !BMS_AFE_OTP_PROVISION
/**
 * @brief Move staged BmsThresholds into the active DM write table atomically.
 */
static void Afe_TakeStaged(void)
{
    uintptr_t key;            /* interrupt state              */
    BmsThresholds thresholds; /* local copy, outside the lock */

    key = HwiP_disable(); /* copy and clear atomically: the task may stage again */
    thresholds = afe_staged;
    afe_stagedPending = false;
    HwiP_restore(key);

    afe_cfgAttempts = 0u; /* new settings: fresh attempts */
    afe_exitOnly = false;

    Afe_BuildWrites(&thresholds);
}

/**
 * @brief Consume staged config without entering CONFIG_UPDATE if all AFE DM codes already match.
 */
static bool Afe_TryConsumeUnchangedStaged(void)
{
    uintptr_t key;
    BmsThresholds thresholds;
    uint16_t otDelayMs;
    uint16_t recoveryMs;
    uint16_t shuntX10;
#if BMS_PACK_GAIN_CAL_ENABLED
    uint16_t packGain;
#endif
    uint16_t candidate[AFE_SETTING_COUNT - 1u];
    bool consumed = false;

    if (((afe_work.configFlags & BMS_AFE_CFG_VERIFIED) == 0u) || (afe_exitOnly == true) ||
        ((afe_work.batteryStatus & (AFE_BATT_POR | AFE_BATT_CFGUPDATE)) != 0u))
    {
        return false;
    }

    key = HwiP_disable();
    thresholds = afe_staged;
    otDelayMs = afe_otDelayMs;
    recoveryMs = afe_recoveryMs;
    shuntX10 = afe_shuntX10;
#if BMS_PACK_GAIN_CAL_ENABLED
    packGain = afe_packGain;
#endif
    HwiP_restore(key);

    Afe_EncodeThresholds(&thresholds, otDelayMs, recoveryMs, shuntX10, candidate);
#if BMS_PACK_GAIN_CAL_ENABLED
    if (packGain != afe_writesPackGain)
    {
        return false;
    }
#endif
    if ((shuntX10 != afe_writesShuntX10) || (memcmp(candidate, afe_values, sizeof(afe_values)) != 0))
    {
        return false;
    }

    /* Confirm nothing changed concurrently before clearing afe_stagedPending. */
    key = HwiP_disable();
    if ((afe_otDelayMs == otDelayMs) && (afe_recoveryMs == recoveryMs) && (afe_shuntX10 == shuntX10) &&
#if BMS_PACK_GAIN_CAL_ENABLED
        (afe_packGain == packGain) &&
#endif
        (memcmp(&afe_staged, &thresholds, sizeof(thresholds)) == 0))
    {
        afe_stagedPending = false;
        consumed = true;
    }
    HwiP_restore(key);

    if (consumed == true)
    {
        afe_work.cellMap = thresholds.cellMap;
        afe_writesCrc = BmsThresholds_Crc(&thresholds);
        afe_work.appliedCrc = afe_writesCrc;
        afe_published->appliedCrc = afe_writesCrc;
    }

    return consumed;
}
#endif

/**
 * @brief Battery Status as it may be acted on: direct reads carry no checksum, and one bad read
 *        with POR set would reconfigure the AFE and log a reset that never was.
 *
 * A bad change (POR or CONFIG_UPDATE appears, or another security state) counts only when the
 * next cycle reads the same; a good one counts at once.
 */
static uint16_t Afe_ConfirmStatus(uint16_t status)
{
    const uint16_t watched = AFE_BATT_POR | AFE_BATT_CFGUPDATE | AFE_BATT_SEC_MASK;
    uint16_t old = afe_work.batteryStatus;
    uint16_t rise = (uint16_t)(status & (AFE_BATT_POR | AFE_BATT_CFGUPDATE) & ~old);
    uint16_t now = status & watched;

    if ((status & AFE_BATT_RSVD) != 0u)
    {
        return old;
    }
    if (((rise != 0u) || (((status ^ old) & AFE_BATT_SEC_MASK) != 0u)) && (now != afe_statusSeen))
    {
        afe_statusSeen = now;
        return (uint16_t)((status & ~(rise | AFE_BATT_SEC_MASK)) | (old & AFE_BATT_SEC_MASK));
    }
    afe_statusSeen = now;

    if ((rise & AFE_BATT_POR) != 0u)
    {
        /* Logged here: the reconfiguration that follows clears POR before the fault map is built. */
        afe_newEdges |= BMS_FAULT_AFE_POR;
        afe_work.activeAfeFaults |= BMS_FAULT_AFE_POR;
        afe_work.latchedAfeFaults |= BMS_FAULT_AFE_POR;
    }
    return status;
}

/**
 * @brief Take over a Safety Alert/Status A..C read, unless it cannot be true.
 *
 * The read has no checksum, so it is checked against two others of the same cycle:
 *  - TRM 13.3.3: only enabled protections set their status. With the settings verified, any
 *    other bit is a corrupted read.
 *  - A new fault must show in Battery Status [SS] or Alarm Status [SSA, SSBC]; "all clear" must
 *    not come while [SS] still says there is a fault.
 * A doubtful read leaves the last good one and is repeated in the next cycle (100 ms). If it
 * persists it is used, without the bits that cannot be.
 */
static void Afe_AbsorbSafety(const uint8_t *raw)
{
    const uint8_t statusA = (uint8_t)afe_values[AFE_PROT_A_BITS - 1u];
    bool verified = (afe_work.configFlags & BMS_AFE_CFG_VERIFIED) != 0u;
    bool odd = ((raw[1] & (uint8_t)~statusA) | (raw[3] & (uint8_t)~AFE_PROT_B_BITS) | raw[5]) != 0u;

    bool ss = (afe_work.batteryStatus & AFE_BATT_SS) != 0u;
    bool alarm = (afe_work.alarmStatus & (AFE_ALARM_SSA | AFE_ALARM_SSBC)) != 0u;
    bool fresh = ((raw[1] & (uint8_t)~afe_work.safety[1]) | (raw[3] & (uint8_t)~afe_work.safety[3]) |
                  (raw[5] & (uint8_t)~afe_work.safety[5])) != 0u;
    bool gone =
        ((raw[1] | raw[3] | raw[5]) == 0u) && ((afe_work.safety[1] | afe_work.safety[3] | afe_work.safety[5]) != 0u);

    if (((verified && odd) || (fresh && !ss && !alarm) || (gone && ss)) && (afe_safetyRejects < AFE_SAFETY_REJECTS))
    {
        afe_safetyRejects++;
        afe_slowCount = AFE_SLOW_EVERY; /* read it again in the next cycle */
        return;
    }
    if ((verified && odd) == false)
    {
        afe_safetyRejects = 0u;
    }

    (void)memcpy(afe_work.safety, raw, sizeof(afe_work.safety));
    if (verified)
    {
        afe_work.safety[1] &= statusA;
        afe_work.safety[3] &= AFE_PROT_B_BITS;
        afe_work.safety[5] = 0u; /* nothing in C is enabled: no COV latch, no host watchdog */
    }
}

/**
 * @brief Build the AFE's part of the fault map (bms_faults.h) and capture its edges for the log.
 *
 * A permanent failure never clears by itself: it counts only when two slow cycles in a row show it.
 *
 * @param[in] raw  8-byte burst read from BQ76952 0x0A..0x11 (odd indices = PF Status A..D).
 */
static void Afe_UpdateFaultMap(const uint8_t raw[8])
{
    uint8_t pf[8] = {0};
    uint8_t n;
    /* safety[] = Alert A, Status A, Alert B, Status B, Alert C, Status C: odd bytes are status. */
    uint8_t a = afe_work.safety[1], b = afe_work.safety[3], c = afe_work.safety[5];
    uint32_t faults = 0; /* bit set = fault active this cycle */

    for (n = 0u; n < sizeof(afe_pfSeen); n++)
    {
        pf[(2u * n) + 1u] = raw[(2u * n) + 1u] & afe_pfSeen[n];
        afe_pfSeen[n] = raw[(2u * n) + 1u];
    }

    if ((a & 0x08u) || (c & 0x10u)) /* Status A bit 3 COV, Status C bit 4 COVL */
    {
        faults |= BMS_FAULT_CELL_OV; /* or its latch */
    }

    if (a & 0x04u) /* Status A bit 2 */
    {
        faults |= BMS_FAULT_CELL_UV;
    }

    if (BMS_CURRENT_SENSING)
    {
        if (a & 0x10u) /* Status A bit 4 */
        {
            faults |= BMS_FAULT_OCC;
        }

        if (a & 0x60u) /* Status A bits 5 OCD1, 6 OCD2 */
        {
            faults |= BMS_FAULT_OCD;
        }
    }

    if (b & 0x40u) /* Status B bit 6 */
    {
        faults |= BMS_FAULT_AFE_HOT;
    }

    if (b & 0xB0u) /* Status B bits 7 OTF, 5 OTD, 4 OTC */
    {
        faults |= BMS_FAULT_OVERTEMP;
    }

    if (b & 0x03u) /* Status B bits 1 UTD, 0 UTC */
    {
        faults |= BMS_FAULT_UNDERTEMP;
    }

    if ((a & 0x0Cu) == 0x0Cu) /* COV and CUV together */
    {
        faults |= BMS_FAULT_OPEN_WIRE;
    }

    if ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) == AFE_BATT_SEC_SEALED) /* cannot be configured */
    {
        faults |= BMS_FAULT_AFE_SEALED;
    }

    if (afe_work.batteryStatus & AFE_BATT_POR) /* AFE reset since last configured */
    {
        faults |= BMS_FAULT_AFE_POR;
    }

    if (pf[1] || pf[3] || pf[5] || pf[7]) /* any permanent failure: the AFE's own memory check is on by default */
    {
        faults |= BMS_FAULT_AFE_FAIL;
    }

    afe_newEdges |= (faults & ~afe_work.activeAfeFaults);  /* new faults only     */
    afe_newClears |= (afe_work.activeAfeFaults & ~faults); /* cleared faults only */
    afe_work.activeAfeFaults = faults;                     /* this cycle            */
    afe_work.latchedAfeFaults |= faults;                   /* since boot            */
    afe_work.faultSampleCycle = afe_work.cycles + 1u;      /* the cycle being built */
}

/**
 * @brief Parse raw bytes in afe_rx[] from a completed I2C operation into afe_work.
 */
static void Afe_Absorb(void)
{
    uint8_t channel; /* cell or NTC index */

    switch (afe_state)
    {
        case BMS_AFE_ST_PROBE:
            if (afe_seq == 0u) /* Battery Status */
            {
                Afe_SetBatteryStatus(Afe_U16(afe_rx));
            }
            else if (afe_seq == 1u) /* DEVICE_NUMBER */
            {
                afe_work.deviceNumber = Afe_U16(afe_rx);
            }
            else /* DA Configuration: USER_VOLTS_CV picks 10 mV or 1 mV stack units */
            {
                afe_daConfig = afe_rx[0];
                afe_work.currentUnit = 1u + (afe_rx[0] & 3u);
                afe_stackUnitMv = ((afe_rx[0] & AFE_DA_USER_VOLTS_CV) != 0u) ? 10u : 1u;
            }

            break;

        case BMS_AFE_ST_RUN: /* afe_seq matches the Afe_CycleOp index */
#if BMS_PACK_GAIN_CAL_ENABLED
            if (afe_op.addr == AFE_SUB_READ_CAL1)
            {
                if (afe_packSamples != 0u)
                {
                    afe_packCountSum += Afe_U16(&afe_rx[6]);
                    afe_packSamples--;
                }

                break;
            }
#endif

            /* The balance op (CB_ACTIVE_CELLS) runs at step 4 on fast cycles and 8/9 on
             * slow ones, so it is recognised by its address, not its step. */
            if (afe_op.addr == AFE_SUB_CB_ACTIVE_CELLS)
            {
                if (afe_confirming == true)
                {
                    afe_balanceRead = Afe_U16(afe_rx); /* reported only: the 5 s refresh repairs it */
                    afe_balanceReadValid = true;
                    afe_confirmDue = false;
                    afe_confirming = false;
                }
                else if (afe_op.kind == AFE_OP_SUB_READ)
                {
                    afe_issuedBalance = Afe_U16(afe_rx);
                    afe_passiveOff = (afe_issuedBalance == 0u);
                    afe_checkPassiveOff = false;
                }
                else
                {
                    afe_issuedBalance = Afe_U16(afe_op.data);
                }

                break;
            }

            switch (afe_seq)
            {
                /*AFE SIDE To telemetry */
                case 0u: /* Battery Status */
                    Afe_SetBatteryStatus(Afe_ConfirmStatus(Afe_U16(afe_rx)));
                    break;
                case 1u: /* 32 bytes: 16 cells x 2 bytes, little-endian mV */
                    for (channel = 0u; channel < BMS_AFE_CHANNELS; channel++)
                    {
                        afe_work.channelMv[channel] = (int16_t)Afe_U16(&afe_rx[2u * channel]); /* max offset 30 */
                    }

                    break;
                case 2u: /* stack and PACK pin voltage in user units */
                    afe_work.stackMv = (uint32_t)Afe_U16(afe_rx) * afe_stackUnitMv;
#if BMS_PACK_GAIN_CAL_ENABLED
                    afe_work.packMv =
                        (uint32_t)Afe_U16(&afe_rx[2]) * afe_stackUnitMv; /* the calibration is of the PACK pin */
#else
                    afe_work.packMv = afe_work.stackMv; /* the pack voltage is the stack: top cell + to cell 1 - */
#endif
                    break; /* user-volts */
                case 3u:   /* Alarm Status (cleared by op 8 if non-zero) */
                    afe_work.alarmStatus = Afe_U16(afe_rx);
                    /* The AFE says it has a new safety fault: read which one in this same cycle, right
                     * after its cells, not up to a second later. */
                    if ((afe_slowCycle == false) &&
                        ((((afe_work.alarmStatus & AFE_ALARM_SSA) != 0u) && (afe_work.safety[1] == 0u)) ||
                         (((afe_work.alarmStatus & AFE_ALARM_SSBC) != 0u) &&
                          ((afe_work.safety[3] | afe_work.safety[5]) == 0u))))
                    {
                        afe_slowCycle = true;
                        afe_slowCount = 0u;
                    }
                    break;
                case 4u: /* 6 bytes of Safety Alert/Status A..C */
                    Afe_AbsorbSafety(afe_rx);
                    break;
                case 5u: /* temperatures in 0.1 K */
                {
                    /* NTC1..NTC6 of the board connector, also used for trims, protection masks and BLE 0xAA. */
                    static const uint8_t offsets[] = BMS_BOARD_NTC_OFFSETS;
                    _Static_assert(AFE_TEMP_BYTES <= sizeof(afe_rx) && AFE_TEMP_BYTES >= 20u, "NTC read size");
                    _Static_assert(sizeof(offsets) == sizeof(afe_work.ntcDc) / sizeof(int16_t), "NTC map");
                    afe_work.dieTempDc = (int16_t)((int32_t)Afe_U16(afe_rx) - 2731); /* 0.1 K -> 0.1 degC */

                    for (channel = 0u; channel < sizeof(offsets); channel++)
                    {
                        uint16_t raw = Afe_U16(&afe_rx[offsets[channel]]);
                        afe_work.ntcDc[channel] = raw > INT16_MAX ? INT16_MAX : (int16_t)((int32_t)raw - 2731);
                    }

                    afe_work.ntcMeasured = (afe_work.configFlags & BMS_AFE_CFG_VERIFIED) != 0u; /* pins set up */
                    break;
                }
                case 6u: /* 8 bytes of PF Alert/Status A..D */
                    Afe_UpdateFaultMap(afe_rx);
                    break;
                case 7u: /* DASTATUS5 bytes 4..7: max/min cell (mV); 20..21 CC3, 28..31 CC3 counts */
                    if (afe_op.addr != AFE_SUB_DASTATUS5) /* left out this time (Afe_CycleOp) */
                    {
                        break;
                    }
                    afe_work.afeMaxCellMv = (int16_t)Afe_U16(&afe_rx[4]);
                    afe_work.afeMinCellMv = (int16_t)Afe_U16(&afe_rx[6]);
                    afe_work.cellStatsCycle = afe_work.cycles + 1u; /* the cycle being completed */

                    if (afe_subLen >= 32u) /* the whole block came back (it is always 32 bytes) */
                    {
                        if (BMS_CURRENT_SENSING) /* voltage build (no shunt): the current stays 0 */
                        {
                            afe_work.cc3Current = (int16_t)Afe_U16(&afe_rx[20]);
                            if (afe_work.currentUnit ==
                                (1u + AFE_DA_USER_AMPS_10MA)) /* the calibration table is in 10 mA */
                            {
                                afe_work.cc3Current = BmsCurrentCal_Apply(afe_work.cc3Current, afe_writesShuntX10);
                            }
                            afe_work.cc3Counts = Afe_CcCounts(&afe_rx[28]);
                        }
                        afe_work.currentsCycle = afe_work.cycles + 1u;
                    }
                    break;
                default:
                    break;
            }

            break;

        case BMS_AFE_ST_REG2:
            if (afe_seq == 0u) /* Battery Status: checked by Afe_Reg2Op */
            {
                Afe_SetBatteryStatus(Afe_U16(afe_rx));
            }
            else if (afe_seq == 1u) /* REG12 Config, 1 byte */
            {
                afe_work.reg12Config = afe_rx[0];
            }
            else /* the REG12_CONTROL write */
            {
                /* REG12_CONTROL written, checksum and length accepted. */
                afe_work.reg2Live = (uint8_t)((afe_reg2On == true) ? BMS_AFE_REG2_LIVE_ON : BMS_AFE_REG2_LIVE_OFF);
                afe_work.reg2Outcome =
                    (uint8_t)((afe_reg2On == true) ? BMS_AFE_REG2_SWITCHED_ON : BMS_AFE_REG2_SWITCHED_OFF);
            }

            break;

#if BMS_AFE_OTP_PROVISION
        case BMS_AFE_ST_OTP:
            Afe_OtpAbsorb();
            break;
#endif

        default: /* other states keep nothing */
            break;
    }
}

/**
 * @brief Dispatch next I2C script operation based on active AFE sequencer state.
 *
 * @param[out] op  Operation struct populated by the active state's script builder.
 *
 * @return true if another operation is queued; false when the current state's script completes.
 */
static bool Afe_NextOp(Afe_Op *op)
{
    switch (afe_state)
    {
        case BMS_AFE_ST_WAKE:  /* one subcommand */
            if (afe_seq != 0u) /* already sent */
            {
                return false;
            }

            /* TRM Command-Only Subcommands: both are volatile and allowed when sealed.
             * Low power lets the AFE sleep; it still measures every 2 s and
             * wakes itself on a fault or a charger (TRM 7.3). */
            Afe_Set(op, AFE_OP_SUB_CMD,
                    (afe_shutdownReq == true) ? AFE_SUB_SHUTDOWN
                    : (afe_lowPower == true)  ? AFE_SUB_SLEEP_ENABLE
                                              : AFE_SUB_SLEEP_DISABLE,
                    0u);

            return true;
        case BMS_AFE_ST_PROBE: /* identify the device */
            return Afe_ProbeOp(afe_seq, op);
        case BMS_AFE_ST_CONFIG: /* write the settings */
            return Afe_ConfigOp(afe_seq, op);
        case BMS_AFE_ST_VERIFY: /* read them back */
            return Afe_VerifyOp(afe_seq, op);
        case BMS_AFE_ST_RUN: /* measure */
            return Afe_CycleOp(afe_seq, op);
        case BMS_AFE_ST_REG2: /* switch REG2 */
            return Afe_Reg2Op(afe_seq, op);
#if BMS_AFE_OTP_PROVISION
        case BMS_AFE_ST_OTP: /* regulator OTP provisioning, sequenced by afe_otpStep */
            return Afe_OtpOp(op);
#endif
        default: /* IDLE, RECOVER, BACKOFF run no script */
            return false;
    }
}

/**
 * @brief Handle script completion and execute state transitions (PROBE -> CONFIG -> VERIFY -> WAKE -> RUN).
 *
 * @param[in] tick  Current 10 ms BMS tick used to timestamp next cycle start.
 *
 * @return true only when a full BMS_AFE_ST_RUN measurement cycle published.
 */
static bool Afe_ScriptDone(uint32_t tick)
{
    switch (afe_state)
    {
        case BMS_AFE_ST_PROBE: /* decide what follows the probe */
            if ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) == AFE_BATT_SEC_NOT_READY)
            {
                afe_work.lastError = (uint8_t)BMS_AFE_ERR_DEVICE_ID; /* not initialized: probe again */
                Afe_Fail(tick);
            }
            else if (afe_work.deviceNumber != AFE_DEVICE_NUMBER) /* not a BQ76952 */
            {
                afe_work.lastError = (uint8_t)BMS_AFE_ERR_DEVICE_ID;
                Afe_Fail(tick);
            }
#if BMS_AFE_OTP_PROVISION
            /* Provisioning image: OTP (first run, or again after the AFE was power-cycled
             * following a run that burned nothing), then measure. Thresholds, current
             * gains and DA Configuration are never written: OTP_WRITE would burn them too. */
            else if ((afe_otpRan == false) || (Afe_OtpRetry() == true))
            {
                Afe_OtpStart();
            }
            else
            {
                afe_work.configFlags = 0u;
                afe_nextCycle = tick;
                Afe_Enter(BMS_AFE_ST_WAKE);
            }
#else
            else if ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) == AFE_BATT_SEC_SEALED)
            {
                afe_work.lastError = (uint8_t)BMS_AFE_ERR_SEALED; /* measure, but cannot configure */
                afe_work.configFlags = 0u;
                afe_nextCycle = tick; /* first cycle at once */
                Afe_Enter(BMS_AFE_ST_WAKE);
            }
            else /* unsealed: configure it */
            {
                if (afe_stagedPending == true) /* settings changed since Open: write the new ones */
                {
                    Afe_TakeStaged();
                }

                Afe_Enter(BMS_AFE_ST_CONFIG);
            }
#endif

            return false;

#if BMS_AFE_OTP_PROVISION
        case BMS_AFE_ST_OTP: /* run over: measure without configuring */
            afe_otpRan = true;
            afe_failsInRow = 0u; /* NACKs while OTP programmed are not a dead bus */

            if (afe_otp.outcome == (uint8_t)BMS_AFE_OTP_RUNNING)
            {
                afe_otp.outcome = (uint8_t)BMS_AFE_OTP_COMM_ERROR;
            }

            afe_work.configFlags = 0u;
            afe_nextCycle = tick;
            Afe_Enter(BMS_AFE_ST_WAKE);

            return false;
#endif

        case BMS_AFE_ST_CONFIG:
            /* EXIT_CFGUPDATE reapplies REG12 Config, including the OTP-on display rail. */
            afe_work.reg2Live = BMS_AFE_REG2_LIVE_POWER_UP;
            if (afe_exitOnly == true) /* that pass only left CONFIG_UPDATE */
            {
                afe_work.configFlags = 0u; /* settings not applied: measure anyway */
                afe_cfgRetryAt = tick + AFE_TICKS_CFG_RETRY;
                afe_nextCycle = tick;
                Afe_Enter(BMS_AFE_ST_WAKE);

                return false;
            }

            afe_work.configFlags = BMS_AFE_CFG_APPLIED; /* written; not yet read back */
            Afe_Enter(BMS_AFE_ST_VERIFY);

            return false;

        case BMS_AFE_ST_VERIFY: /* every value read back matched */
            afe_work.configFlags = (uint8_t)(BMS_AFE_CFG_APPLIED | BMS_AFE_CFG_VERIFIED);
            afe_work.appliedCrc = afe_writesCrc; /* which settings are on the AFE */
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_NONE;
            afe_cfgAttempts = 0u;
            afe_nextCycle = tick; /* first cycle at once */
            Afe_Enter(BMS_AFE_ST_WAKE);

            return false;

        case BMS_AFE_ST_WAKE: /* SLEEP permission set (or SHUTDOWN sent): measure */
            afe_shutdownReq = false;
            afe_nextCycle = tick;
            Afe_Enter(BMS_AFE_ST_RUN);

            return false;

        case BMS_AFE_ST_REG2:
            /* Wait briefly after switching J12 REG2 so shared-bus power-up/down glitches settle. */
            if ((afe_work.reg2Outcome == (uint8_t)BMS_AFE_REG2_SWITCHED_ON) ||
                (afe_work.reg2Outcome == (uint8_t)BMS_AFE_REG2_SWITCHED_OFF))
            {
                afe_nextCycle = tick + AFE_TICKS_REG2_SETTLE;
                afe_reg2GraceUntil = tick + AFE_TICKS_REG2_GRACE;
                afe_reg2Settling = true;
            }
            else
            {
                afe_nextCycle = tick;
            }
            Afe_Enter(BMS_AFE_ST_RUN);

            return false;

        case BMS_AFE_ST_RUN: /* a measurement cycle completed */
            afe_work.cycles++;
            afe_failsInRow = 0u; /* the bus works                   */
            afe_reg2Settling = false;
            *afe_published = afe_work; /* publish the whole cycle at once */
            afe_faultEdges |= afe_newEdges;
            afe_faultClearEdges |= afe_newClears;
            afe_newEdges = 0u;
            afe_newClears = 0u;
            Afe_Enter(BMS_AFE_ST_RUN); /* next cycle from op 0            */

#if BMS_AFE_OTP_PROVISION
            /* Provisioning image: never configure. Re-run OTP when the AFE was power-cycled
             * after a run that burned nothing; close a CONFIG_UPDATE left open. */
            if (Afe_OtpRetry() == true)
            {
                Afe_OtpStart();
            }
            else if (((afe_work.batteryStatus & AFE_BATT_CFGUPDATE) != 0u) &&
                     ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) != AFE_BATT_SEC_SEALED))
            {
                afe_exitOnly = true;
                Afe_Enter(BMS_AFE_ST_CONFIG);
            }
#else
            /* Settings lost (AFE reset) or left in CONFIG_UPDATE: apply again.
             * A reset earns fresh attempts; a stuck CONFIG_UPDATE keeps the count. */
            if (((afe_work.batteryStatus & (AFE_BATT_POR | AFE_BATT_CFGUPDATE)) != 0u) &&
                ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) != AFE_BATT_SEC_SEALED))
            {
                if ((afe_work.batteryStatus & AFE_BATT_POR) != 0u) /* the AFE reset */
                {
                    afe_cfgAttempts = 0u;
                    afe_exitOnly = false;
                }

                afe_work.configFlags = 0u;
                Afe_Enter(BMS_AFE_ST_CONFIG);
            }
            /* Gave up before: without the settings there is no thermistor protection, so
             * keep trying, one pass at a time (a failure goes back to measuring). */
            else if ((afe_exitOnly == true) && (Afe_Reached(tick, afe_cfgRetryAt) == true) &&
                     ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) != AFE_BATT_SEC_SEALED))
            {
                afe_exitOnly = false;
                afe_cfgAttempts = AFE_CFG_ATTEMPTS - 1u;
                Afe_Enter(BMS_AFE_ST_CONFIG);
            }
#endif
            else if ((afe_lowPower == true) && ((afe_work.batteryStatus & AFE_BATT_SLEEP_ALLOWED) == 0u))
            {
                /* Low power but SLEEP not allowed (AFE reset or refused): ask again, once per 2 s cycle. */
                Afe_Enter(BMS_AFE_ST_WAKE);
            }
            else if ((afe_lowPower == false) && afe_slowCycle &&
                     (afe_work.batteryStatus & (AFE_BATT_SLEEP_ALLOWED | AFE_BATT_SLEEP)) != 0u)
            {
                /* A sealed reset or a rejected command can restore SLEEP_EN.
                 * Recheck with normal telemetry and retry at most once a second. */
                Afe_Enter(BMS_AFE_ST_WAKE);
            }

            return true;

        default: /* IDLE, RECOVER, BACKOFF: no script */
            return false;
    }
}

/**
 * @brief Compare verified read-back DM bytes in afe_rx[] against staged target configuration.
 *
 * Also captures DA_CONFIG current scaling unit byte into @c afe_work.currentUnit.
 *
 * @return true if all bytes match the expected written threshold value.
 */
static bool Afe_VerifyMatches(void)
{
    const Afe_Write *write = &afe_writes[afe_seq]; /* afe_seq < AFE_WRITE_COUNT (Afe_VerifyOp) */
    uint32_t expected = Afe_WriteValue(write);

    if (write->addr == AFE_DM_DA_CONFIG)
    {
        afe_work.currentUnit = 1u + (afe_rx[0] & 3u);
    }

#if BMS_PACK_GAIN_CAL_ENABLED
    if (write->addr == AFE_DM_PACK_GAIN)
    {
        /* Outside CONFIG_UPDATE the AFE answers with the gain in use (TRM 4.10), so after
         * writing 0 the answer may be the factory trim instead of 0. */
        afe_packGainUsed = Afe_U16(afe_rx);

        if (expected == 0u)
        {
            return true;
        }
    }
#endif

    return memcmp(afe_rx, &expected, write->len) == 0; /* little-endian CC2340 */
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Register the SWI wakeup callback used when BLE or I2C events need immediate engine service.
 *
 * @param[in] wakeFn  Function pointer that posts the core BMS SWI.
 */
void BmsAfe_SetWakeFn(void (*wakeFn)(void))
{
    afe_wakeFn = wakeFn;
}

/**
 * @brief Initialize BQ76952 AFE state machine, clear any wedged SDA, open I2C, and begin PROBE.
 *
 * Called once from task context during startup before starting the core periodic clock.
 *
 * @param[in] i2cIndex    SysConfig I2C peripheral index (CONFIG_I2C_BMS).
 * @param[in] thresholds  Initial validated protection and balancing thresholds for CONFIG.
 *
 * @return true if I2C driver opened and PROBE started; false if driver open failed (RECOVER).
 */
bool BmsAfe_Open(uint_least8_t i2cIndex, const BmsThresholds *thresholds, BmsAfe_Reading *published)
{
    afe_published = published;
    /* Reset both working cycle buffer and published reading snapshot. */
    (void)memset(&afe_work, 0, sizeof(afe_work));
    (void)memset(afe_published, 0, sizeof(*afe_published));
    afe_reg2Settling = false;
    afe_reg2GraceUntil = 0u;

    /* Capture SysConfig I2C handle index and precompute BQ76952 DM register table. */
    afe_i2cIndex = i2cIndex;
    afe_staged = *thresholds; /* base for a rebuild when the timing (or shunt) changes */
    afe_stagedPending = false;
    Afe_BuildWrites(thresholds);

    /* Clock 9 SCL pulses if the AFE holds SDA low across an MCU-only reset. */
    Afe_BusClear();

    /* Initialize TI I2C driver stack and open CONFIG_I2C_BMS in 100 kHz callback mode. */
    I2C_init();
    afe_i2c = Afe_OpenDriver();

    /* Fall back to task-context RECOVER state if the driver failed to open. */
    if (afe_i2c == NULL)
    {
        afe_work.lastError = (uint8_t)BMS_AFE_ERR_DRIVER;
        afe_recovered = false;
        Afe_Enter(BMS_AFE_ST_RECOVER);

        return false;
    }

    /* Enter PROBE state to verify BQ76952 identity and security mode. */
    Afe_Enter(BMS_AFE_ST_PROBE);

    return true;
}

/**
 * @brief Read current live AFE state machine enum value atomically.
 *
 * @return Current BmsAfe_State cast as uint8_t.
 */
uint8_t BmsAfe_EngineState(void)
{
    return (uint8_t)afe_state;
}

uint8_t BmsAfe_LastError(void)
{
    return afe_work.lastError;
}

/**
 * @brief Copy live AFE diagnostics from in-progress cycle under brief interrupt lock.
 *
 * @param[out] out  Destination reading struct updated with live state, error, status, and counters.
 */
void BmsAfe_LiveStatus(BmsAfe_Reading *out)
{
    uintptr_t key; /* interrupt state to restore */

    if (out == NULL) /* nothing to fill */
    {
        return;
    }

    /* Disable interrupts briefly so SWI/I2C ISR cannot tear fields during copy. */
    key = HwiP_disable();
    out->state = (uint8_t)afe_state;
    out->lastError = afe_work.lastError;
    out->batteryStatus = afe_work.batteryStatus;
    out->configFlags = afe_work.configFlags;
    out->appliedCrc = afe_work.appliedCrc;
    out->busRecoveries = afe_work.busRecoveries;
    out->readsFailed = afe_work.readsFailed;
    out->deviceNumber = afe_work.deviceNumber;
    HwiP_restore(key);
}

/**
 * @brief Check whether the AFE engine is parked in ST_RECOVER waiting for task-context I2C reopen.
 *
 * @return true when BmsAfe_Recover() must be called by the BLE/service task.
 */
bool BmsAfe_NeedsRecovery(void)
{
    return (afe_state == BMS_AFE_ST_RECOVER) && (afe_recovered == false);
}

/**
 * @brief Stage validated BmsThresholds from BLE task to apply at next cycle boundary.
 *
 * @param[in] thresholds  New thresholds snapshot to write into BQ76952 Data Memory.
 */
void BmsAfe_RequestConfig(const BmsThresholds *thresholds)
{
    uintptr_t key;

    if ((thresholds == NULL) ||
        (BMS_AFE_OTP_PROVISION != 0)) /* nothing to stage; a provisioning image never configures */
    {
        return;
    }

    /* Atomically swap staged thresholds so SWI reads a consistent copy. */
    key = HwiP_disable();
    afe_staged = *thresholds;
    afe_stagedPending = true;
    HwiP_restore(key);

    /* Wake SWI immediately if core was idling in a low-power cycle wait. */
    if (afe_wakeFn != NULL)
    {
        afe_wakeFn();
    }
}

/**
 * @brief Consume and clear latched new-fault edge bits recorded since the last poll.
 *
 * @return Bitmask of newly raised AFE faults (plus I2C recovery bit for fault logging).
 */
uint32_t BmsAfe_TakeFaultEdges(void)
{
    uintptr_t key;
    uint32_t edges;

    key = HwiP_disable(); /* read and clear against the SWI */
    edges = afe_faultEdges;
    afe_faultEdges = 0u;
    HwiP_restore(key);

    return edges;
}

/**
 * @brief Take and clear the fault edges cleared since the last call.
 */
uint32_t BmsAfe_TakeFaultClearEdges(void)
{
    uintptr_t key;
    uint32_t edges;

    key = HwiP_disable(); /* read and clear against the SWI */
    edges = afe_faultClearEdges;
    afe_faultClearEdges = 0u;
    HwiP_restore(key);

    return edges;
}

/**
 * @brief Return live 5 V REG2 rail state, returning UNKNOWN while a switch or CONFIG is in flight.
 *
 * @return Current BmsAfe_Reg2Live enumeration.
 */
BmsAfe_Reg2Live BmsAfe_Reg2State(void)
{
    uintptr_t key = HwiP_disable();
    bool changing =
        afe_reg2Request != AFE_REG2_REQ_NONE || afe_state == BMS_AFE_ST_REG2 || afe_state == BMS_AFE_ST_CONFIG;
    BmsAfe_Reg2Live live = changing ? BMS_AFE_REG2_LIVE_UNKNOWN : (BmsAfe_Reg2Live)afe_work.reg2Live;
    HwiP_restore(key);
    return live;
}

BmsAfe_Reg2Outcome BmsAfe_Reg2Result(void)
{
    uintptr_t key = HwiP_disable();
    BmsAfe_Reg2Outcome outcome = (BmsAfe_Reg2Outcome)afe_work.reg2Outcome;
    HwiP_restore(key);
    return outcome;
}

/**
 * @brief Request enabling or disabling the BQ76952 REG2 5 V external regulator from BLE cmd 0x15.
 *
 * @param[in] on  true to enable REG2 (3.3 V REG1 remains untouched); false to turn REG2 off.
 */
void BmsAfe_RequestReg2(bool on)
{
    uintptr_t key;

    key = HwiP_disable(); /* request and stamp flag change together */
    afe_reg2Request = (on == true) ? AFE_REG2_REQ_ON : AFE_REG2_REQ_OFF;
    afe_reg2Stamped = false; /* the expiry counts from this request */
    HwiP_restore(key);

    if (afe_wakeFn != NULL) /* run the SWI now, even inside a long low-power wait */
    {
        afe_wakeFn();
    }
}

/**
 * @brief Inform the AFE engine whether low-power 2 s / AFE SLEEP polling is permitted.
 *
 * @param[in] lowPower  true to allow AFE SLEEP and slow cadence; false for continuous 100 ms polling.
 */
void BmsAfe_SetLowPower(bool lowPower)
{
    afe_lowPowerReq = lowPower; /* one byte; taken at the next cycle boundary */

    if (afe_wakeFn != NULL) /* apply without waiting out the current period */
    {
        afe_wakeFn();
    }
}

/**
 * @brief Switch the AFE off at the next cycle boundary (bms_core.c decides when).
 */
void BmsAfe_RequestShutdown(void)
{
    afe_shutdownReq = true;

    if (afe_wakeFn != NULL)
    {
        afe_wakeFn();
    }
}

/**
 * @brief Query SWI engine ticks remaining before next scheduled measurement cycle.
 *
 * @param[in] tick  Current SWI engine tick count.
 *
 * @return Ticks to wait until next cycle, or 0 if work/staged updates are pending immediately.
 */
uint32_t BmsAfe_IdleTicks(uint32_t tick)
{
    int32_t left; /* signed: a past deadline gives a negative value */

    /* Idle only between measurement cycles, with nothing requested or in flight. */
    if ((afe_state != BMS_AFE_ST_RUN) || (afe_opActive != 0u) || (afe_seq != 0u) || (afe_xferPending == true) ||
        (afe_stagedPending == true) || (afe_reg2Request != AFE_REG2_REQ_NONE) || (afe_lowPowerReq != afe_lowPower) ||
        (afe_shutdownReq == true))
    {
        return 0u;
    }

    left = (int32_t)(afe_nextCycle - tick); /* wrap-safe difference */

    return (left > 0) ? (uint32_t)left : 0u;
}

/**
 * @brief Report whether the AFE engine is currently operating in low-power SLEEP cadence.
 *
 * @return true when low-power cadence is active; false when polling at 100 ms.
 */
bool BmsAfe_LowPower(void)
{
    return afe_lowPower;
}

/**
 * @brief Release a stuck I2C bus by clocking up to 9 SCL pulses followed by a STOP condition.
 *
 * Only drives the bus if SDA stays continuously low with SCL high for 1 ms (held by BQ76952);
 * leaves pins untouched when the bus is already idle.
 */
static void Afe_BusClear(void)
{
    uint32_t start = Afe_NowUs(); /* start of the 1 ms observation        */
    uint8_t pulse;                /* clock pulses sent                     */
    bool held = true;             /* SDA low with SCL idle the whole time  */

    /* Release both lines: inputs, no internal pull (the board pulls up). */
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SCL, GPIO_CFG_INPUT_INTERNAL | GPIO_CFG_IN_NOPULL);
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SDA, GPIO_CFG_INPUT_INTERNAL | GPIO_CFG_IN_NOPULL);

    do
    {
        /* SDA released, or someone clocking: the bus is not stuck. */
        if ((GPIO_read(CONFIG_GPIO_I2C_BMS_SDA) != 0u) || (GPIO_read(CONFIG_GPIO_I2C_BMS_SCL) == 0u))
        {
            held = false;
            break;
        }

        Afe_DelayUs(2u);
    } while ((Afe_NowUs() - start) < AFE_STUCK_US); /* bounded: 1 ms */

    if (held == false) /* nothing to free: leave the lines alone */
    {
        return;
    }

    /* Drive SCL open-drain, starting high. */
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SCL, GPIO_CFG_OUTPUT_INTERNAL | GPIO_CFG_OUT_OD_NOPULL | GPIO_CFG_OUT_HIGH);

    /* Up to nine clocks, stopping as soon as the target lets SDA go. */
    for (pulse = 0u; (pulse < AFE_CLEAR_PULSES) && (GPIO_read(CONFIG_GPIO_I2C_BMS_SDA) == 0u); pulse++)
    {
        GPIO_write(CONFIG_GPIO_I2C_BMS_SCL, 0u); /* SCL low  */
        Afe_DelayUs(AFE_CLEAR_HALF_US);
        GPIO_write(CONFIG_GPIO_I2C_BMS_SCL, 1u); /* SCL high */
        Afe_DelayUs(AFE_CLEAR_HALF_US);
    }

    /* STOP: SDA rises while SCL is high. */
    GPIO_write(CONFIG_GPIO_I2C_BMS_SCL, 0u); /* SCL low */
    Afe_DelayUs(AFE_CLEAR_HALF_US);
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SDA, GPIO_CFG_OUTPUT_INTERNAL | GPIO_CFG_OUT_OD_NOPULL | GPIO_CFG_OUT_LOW);
    Afe_DelayUs(AFE_CLEAR_HALF_US);          /* SDA low while SCL is low */
    GPIO_write(CONFIG_GPIO_I2C_BMS_SCL, 1u); /* SCL high */
    Afe_DelayUs(AFE_CLEAR_HALF_US);
    GPIO_write(CONFIG_GPIO_I2C_BMS_SDA, 1u); /* SDA rises: STOP */
    Afe_DelayUs(AFE_CLEAR_HALF_US);
    /* Release both lines again. */
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SDA, GPIO_CFG_INPUT_INTERNAL | GPIO_CFG_IN_NOPULL);
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SCL, GPIO_CFG_INPUT_INTERNAL | GPIO_CFG_IN_NOPULL);
}

/**
 * @brief Task-context I2C recovery: clock out stuck SDA/SCL and reopen CONFIG_I2C_BMS cleanly.
 */
void BmsAfe_Recover(void)
{
    I2C_Handle handle; /* newly opened driver */

    if (BmsAfe_NeedsRecovery() == false) /* nothing to do */
    {
        return;
    }

    /*
     * The cancel was tried on an earlier pass and still never called back:
     * the driver will not give the transaction back (a line held through the
     * STOP). Close it anyway, as the old firmware did: I2C_open rebuilds the
     * queue and lock, and I2C_close's empty-queue check is a DebugP_assert
     * (compiled out). Closing masks the interrupt and destructs the driver's
     * Hwi/Swi, so no callback can follow. The standby constraint I2C_transfer
     * set is released only by the transfer's completion: released here when
     * that never came.
     */
    if (afe_xferPending && !afe_xferDone && (afe_recoverPasses >= (AFE_RECOVER_PASSES - 1u)))
    {
        I2C_close(afe_i2c);
        afe_i2c = NULL;

        if (afe_xferDone == false) /* still not completed: its constraint is held */
        {
#if AFE_HW_BUS_PROBE
            (void)Power_releaseConstraint(PowerLPF3_DISALLOW_STANDBY);
#else
            Test_ReleaseStandby();
#endif
        }

        afe_xferPending = false; /* the closed driver owns nothing */
    }

    /* SDK I2CLPF3_close requires an empty transaction queue. Cancellation
     * requests a STOP asynchronously. Free a held bus, restore the I2C pins
     * and let the driver return the transaction before closing the handle. */
    if (afe_xferPending && !afe_xferDone) /* the driver still owns a transaction */
    {
        GPIO_PinConfig sclConfig, sdaConfig;                    /* I2C pin settings to restore */
        uint32_t sclMux = GPIO_getMux(CONFIG_GPIO_I2C_BMS_SCL); /* I2C peripheral mux          */
        uint32_t sdaMux = GPIO_getMux(CONFIG_GPIO_I2C_BMS_SDA);
        GPIO_getConfig(CONFIG_GPIO_I2C_BMS_SCL, &sclConfig);
        GPIO_getConfig(CONFIG_GPIO_I2C_BMS_SDA, &sdaConfig);
        Afe_BusClear(); /* the pins act as GPIOs for the clear */
        GPIO_setConfigAndMux(CONFIG_GPIO_I2C_BMS_SDA, sdaConfig, sdaMux);
        GPIO_setConfigAndMux(CONFIG_GPIO_I2C_BMS_SCL, sclConfig, sclMux);

        if (!afe_xferDone) /* still not called back: cancel it */
        {
            I2C_cancel(afe_i2c);
        }

        if (afe_recoverPasses < UINT8_MAX) /* the next pass closes it regardless */
        {
            afe_recoverPasses++;
        }

        return; /* close and reopen on a later pass, after the callback */
    }

    /* In task context the callback's SWI has completed its queue cleanup. */
    if (afe_i2c != NULL) /* close the old handle */
    {
        I2C_close(afe_i2c);
        afe_i2c = NULL;
    }

    Afe_BusClear(); /* driver closed: the pins are free to drive */

    handle = Afe_OpenDriver();

    if (handle == NULL) /* open refused */
    {
        afe_work.lastError = (uint8_t)BMS_AFE_ERR_DRIVER;

        return; /* tried again on the next BLE task pass */
    }

    afe_i2c = handle;
    afe_xferPending = false;  /* nothing in flight on the new handle */
    afe_driverWedged = false; /* a fresh queue and lock               */
    afe_recoverPasses = 0u;

    if (afe_work.busRecoveries < 255u) /* saturating count (one telemetry byte) */
    {
        afe_work.busRecoveries++;
    }

    afe_recovered = true; /* the SWI re-probes on its next step */
}

/**
 * @brief Non-blocking top-level BQ76952 state machine stepped from BmsCore_SwiHandler().
 *
 * @param[in] tick        Current 10 ms BMS core tick count.
 * @param[in] cellsReady  Callback invoked right after VC1..VC16 burst completes (runs models).
 *
 * @return true when a complete cycle finished and published a fresh reading.
 */
bool BmsAfe_Step(uint32_t tick, BmsAfe_CellsReady cellsReady)
{
    Afe_Op op;              /* next operation of the script   */
    Afe_RunResult result;   /* state of the running operation */
    bool cycleDone = false; /* a measurement cycle completed  */
    uint8_t guard;          /* loop bound                     */

    /* Start the expiry clock of a REG2 request the first time it is seen. */
    if ((afe_reg2Request != AFE_REG2_REQ_NONE) && (afe_reg2Stamped == false))
    {
        afe_reg2Since = tick;
        afe_reg2Stamped = true;
    }

    /* Bounded: each pass starts at most one transaction or finishes waiting. */
    for (guard = 0u; guard < 8u; guard++)
    {
        switch (afe_state)
        {
            case BMS_AFE_ST_IDLE: /* not opened */
                return cycleDone;

            case BMS_AFE_ST_RECOVER:
                if (afe_recovered == true) /* the BLE task reopened the driver: start over */
                {
                    Afe_Enter(BMS_AFE_ST_PROBE);
                    break;
                }

                return cycleDone; /* waiting for the BLE task */

            case BMS_AFE_ST_BACKOFF:
                if (Afe_Reached(tick, afe_backoffUntil) == false) /* still backing off */
                {
                    return cycleDone;
                }

#if !BMS_AFE_OTP_PROVISION
                if ((afe_backoffTo == BMS_AFE_ST_CONFIG) && (afe_stagedPending == true))
                {
                    Afe_TakeStaged(); /* apply newest staged config on the immediate retry */
                }
#endif
                afe_nextCycle = tick; /* measure at once after the retry */
                Afe_Enter(afe_backoffTo);
                break;

            case BMS_AFE_ST_RUN:
                if (afe_opActive == 0u) /* between operations: anything to do first? */
                {
                    /* New thresholds at a cycle boundary (not possible when sealed). */
                    if ((BMS_AFE_OTP_PROVISION == 0) && (afe_seq == 0u) && (afe_stagedPending == true) &&
                        ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) != AFE_BATT_SEC_SEALED))
                    {
#if !BMS_AFE_OTP_PROVISION
                        if (Afe_TryConsumeUnchangedStaged() == false)
                        {
                            Afe_TakeStaged();
                            Afe_Enter(BMS_AFE_ST_CONFIG);
                            break;
                        }
#endif
                    }

                    if ((afe_seq == 0u) && (afe_shutdownReq == true))
                    {
                        Afe_Enter(BMS_AFE_ST_WAKE);
                        break;
                    }

                    /* Low power on or off: switch the AFE's SLEEP permission now. */
                    if ((afe_seq == 0u) && (afe_lowPowerReq != afe_lowPower))
                    {
                        afe_lowPower = afe_lowPowerReq;
                        if (afe_lowPower == false)
                        {
                            /* Refresh Safety/NTCs/DASTATUS5 on the very first wake cycle. */
                            afe_slowCount = AFE_SLOW_EVERY;
                        }
                        afe_nextCycle = tick;
                        Afe_Enter(BMS_AFE_ST_WAKE);
                        break;
                    }

                    /* Thresholds first; REG2 at the next cycle boundary. */
                    if ((afe_seq == 0u) && (afe_reg2Request != AFE_REG2_REQ_NONE) && (Afe_TakeReg2(tick) == true))
                    {
                        Afe_Enter(BMS_AFE_ST_REG2);
                        break;
                    }

                    if ((afe_seq == 0u) && (Afe_Reached(tick, afe_nextCycle) == false)) /* cycle not due yet */
                    {
                        return cycleDone;
                    }

                    if (afe_seq == 0u) /* a cycle starts: schedule the next one */
                    {
                        /* Fixed rate; after an overrun start fresh, never catch up. */
                        uint32_t period = (afe_lowPower == true) ? AFE_TICKS_CYCLE_LP : AFE_TICKS_CYCLE;

                        afe_nextCycle = (Afe_Reached(tick, afe_nextCycle + period) == true) ? (tick + period)
                                                                                            : (afe_nextCycle + period);
                        afe_balanceTick = tick;
                        afe_slowCount++;
                        /* Every low-power cycle reads everything (safety, temperatures). */
                        afe_slowCycle = (afe_slowCount >= AFE_SLOW_EVERY) || afe_lowPower;

                        if (afe_slowCycle == true) /* restart the count to the next slow cycle */
                        {
                            afe_slowCount = 0u;
                        }
                    }
                }

                /* fall through to run the script */
            case BMS_AFE_ST_PROBE:
            case BMS_AFE_ST_CONFIG:
            case BMS_AFE_ST_VERIFY:
            default:
                if (afe_opActive == 0u) /* load the next operation */
                {
                    if (Afe_NextOp(&op) == false) /* script finished: pick the next state */
                    {
                        cycleDone = (Afe_ScriptDone(tick) == true) || cycleDone;
                        break;
                    }

                    Afe_Begin(&op);
                }

                result = Afe_RunOp(tick);

                if (result == AFE_RUN_BUSY) /* transfer or wait in progress: next tick */
                {
                    return cycleDone;
                }

                afe_opActive = 0u; /* the operation ended */

                if (result == AFE_RUN_FAILED) /* bus error, timeout or bad response */
                {
                    Afe_Fail(tick);

                    return cycleDone;
                }

                if ((afe_state == BMS_AFE_ST_VERIFY) && (Afe_VerifyMatches() == false)) /* read-back differs */
                {
                    afe_work.lastError = (uint8_t)BMS_AFE_ERR_VERIFY;
                    afe_work.configFlags = BMS_AFE_CFG_APPLIED; /* written, not verified */
                    Afe_Fail(tick);

                    return cycleDone;
                }

                Afe_Absorb(); /* keep what was read */

                /* Cells just read: step the models now, at a fixed offset from the
                 * cycle start, before the slower temperature and status reads. */
                if ((afe_state == BMS_AFE_ST_RUN) && (afe_seq == 1u) && (cellsReady != NULL))
                {
                    cellsReady(&afe_work, tick);
                }

                afe_seq++; /* next operation     */
                break;
        }
    }

    return cycleDone;
}