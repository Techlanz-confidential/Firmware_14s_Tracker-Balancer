/**
 * @file  bms_core.c
 * @brief Real-time BMS core: 10 ms RTC-backed ClockP tick, SW1/ALERT handling,
 *        DIO23 charge protection state machine, and Storage/Passive balancing.
 *
 * Non-blocking state machines run in a priority-0 SwiP. DIO23 (CONFIG_GPIO_MOS_SW)
 * starts High to allow charging and is driven Low only on charge-side faults: AFE cell
 * overvoltage (COV/COVL, default >= 4250 mV, recovers <= 4210 mV), AFE OCC, or charge
 * over/undertemperature on any of the six thermistors (defaults >= 60.0 C recovers
 * <= 55.0 C, <= 0.0 C recovers >= 5.0 C, each held for the OT delay, default 10 s), or
 * the app's 0x1B 0, or an open cell wire found in Charge. Nothing starts a cut in Discharge;
 * a cut holds until its fault clears. Never cut by: discharge faults, the current sensor, an
 * open or shorted thermistor, AFE die overtemperature and every other AFE or peripheral fault.
 * Passive cell balancing follows BQ76952 TRM Section 10.1 and TI SLUAA81: only
 * non-adjacent populated cells bleed (at most 2 in Standby, 4 in Storage), a bleeding
 * cell keeps its slot unless another is 10 mV higher, and all of it stops at once on
 * faults, temperature violations, overvoltage, or an AFE die >= 70 C (resumes <= 60 C).
 * A BMS fault (bms_faults.h) wakes the board and keeps it awake; an undervoltage only down to
 * the shutdown voltage, if one is set. Balancing runs only while awake (AFE in NORMAL mode), in two places:
 *   - Standby levelling: chart Standby, spread >= balStartMv for 1 s, until the
 *     spread is <= balStopMv; the chart's pas_bal_en input holds it in Standby.
 *   - Storage: a latched state entered from Sleep by the auto-storage timer; it
 *     drains cells above the storage target and keeps the board awake while doing
 *     so. It ends on a 10 s SW1 hold or once every cell is at the target (both to
 *     Standby), or when the chart enters Charge/Discharge (or any other state).
 */
#include "bms_core.h"

#include <stddef.h>
#include <string.h>

#include <ti/drivers/GPIO.h>
#include <ti/drivers/dpl/ClockP.h>
#include <ti/drivers/dpl/HwiP.h>
#include <ti/drivers/dpl/SwiP.h>
#include "ti_drivers_config.h"
#include "1_Init/bms_board.h"
#include "6_SOC_Indicator/bms_features.h"
#include "bms_faults.h"

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

#define BMS_CORE_TICK_US          (BMS_CORE_TICK_MS * 1000u)
#define BMS_CORE_TICKS_PER_SEC    (1000u / BMS_CORE_TICK_MS)
#define BMS_CORE_TICKS_PER_MIN    (60u * BMS_CORE_TICKS_PER_SEC)
#define BMS_CORE_SWI_PRIORITY     (0u)
#define BMS_CORE_READ_TRIES       (8u)
#define BMS_CORE_MIN_WAIT         (3u)
#define BMS_CORE_BTN_DEBOUNCE_TK  (3u)
#define BMS_CORE_WAKE_FAST_TICKS  (100u)

#define BMS_CORE_AFE_SSA_CUV_BIT  (0x04u)
#define BMS_CORE_AFE_SSA_COV_BIT  (0x08u)
#define BMS_CORE_AFE_SSA_OCC_BIT  (0x10u)
#define BMS_CORE_AFE_SSC_COVL_BIT (0x10u) /* Safety Status C COVL only                    */
#define BMS_CORE_AFE_FAULT_BLOCK_MASK (1u << 0) /* COV/COVL only (no peripheral/discharge) */

#define BMS_CORE_BAL_MIN_TEMP_DC  (100)
#define BMS_CORE_BAL_MAX_TEMP_DC  (600)
#define BMS_CORE_AFE_STALE_TICKS  (500u)  /* 5 s without a completed AFE cycle: the stored state is old */
#define BMS_CORE_AFE_LOST_TICKS   (1000u) /* 10 s: BMS_FAULT_AFE_LOST                         */
/* Overcurrent (buildMode 2), checked on every new CC3 reading, one a second awake. */
#define BMS_CORE_OC_DELAY_TICKS   (50u)   /* a second reading over the limit confirms it      */
#define BMS_CORE_OCC_HOLD_TICKS   (3000u) /* the cut itself stops the current: retry after 30 s */
/* Current sensor check (buildMode 2), see BmsCore_StepSensor. */
#define BMS_CORE_SENSOR_MAX_MA    (320000) /* near the +-327 A end of the range: not a real current   */
#define BMS_CORE_SENSOR_ZERO_MA   (200)    /* under this no current flows                              */
#define BMS_CORE_SENSOR_REAL_MA   (1000)   /* over this the sensor evidently works                     */
#define BMS_CORE_SENSOR_COUNT     (3u)     /* readings in a row                                        */
#define BMS_CORE_SENSOR_MOVE_MV   (150)    /* average cell, without a current                          */
#define BMS_CORE_SENSOR_STILL_MV  (20)     /* ... and this little over a whole window ends the fault   */
#define BMS_CORE_SENSOR_SETTLE_TK (6000u)  /* 60 s: the cells jump when a current stops                */
#define BMS_CORE_SENSOR_REST_TK   (60000u) /* 10 min: cells rise by themselves after a discharge       */
#define BMS_CORE_SENSOR_WINDOW_TK (180000u) /* 30 min */
/* Shutdown voltage (protection field 24). */
#define BMS_CORE_SHUTDOWN_HOLD_TK (3000u)  /* 30 s under it, resting                                   */
#define BMS_CORE_SHUTDOWN_BOOT_TK (30000u) /* never in the first 5 min: time to charge an empty pack   */
#define BMS_CORE_SHUTDOWN_TRIES   (5u)     /* the AFE stays on while a charger holds it: give up       */
#define BMS_CORE_PACK_MIN_MV      (5000u) /* under 5 V: no reading, not a pack voltage */
#define BMS_CORE_LEVEL_MAX_CELLS   BMS_BOARD_BALANCE_MAX /* Standby levelling: never two neighbours (die/NTC protected) */
#define BMS_CORE_STORAGE_MAX_CELLS BMS_BOARD_BALANCE_MAX /* Storage: the same (guarded by 70 C die & NTC OT)           */
#define BMS_CORE_BAL_HOLD_MV      (10)  /* a bleeding cell keeps its slot unless beaten by 10 mV  */
#define BMS_CORE_DIE_HOT_DC       (700) /* AFE die >= 70.0 C: pause all balancing               */
#define BMS_CORE_DIE_COOL_DC      (600) /* ... until it is back <= 60.0 C                         */
#define BMS_CORE_LEVEL_CONFIRM    (10u) /* cycles (1 s awake) a limit must hold before a start or a stop */
#define BMS_CORE_BAL_WARM_DC      (120) /* Standby levelling paused at <= 10.0 C goes on from 12.0 C */
#define BMS_CORE_BAL_COOL_DC      (550) /* ... paused at >= 60.0 C goes on from 55.0 C               */
#define BMS_CORE_BAL_PAUSE_TICKS  (180000u) /* 30 min: Standby is held this long for a paused one    */
#define BMS_CORE_LEVEL_MIN_STOP_MV (5u) /* levelling always ends at a 5 mV spread or more           */
#define BMS_CORE_STORAGE_HYST_MV  (10)  /* Storage starts only with a cell 10 mV above its target   */
#define BMS_CORE_STORAGE_EXIT_S   (10u) /* SW1 held this long leaves Storage for Standby            */

#if defined(__clang__) || defined(__GNUC__)
#define BMS_CORE_NOINLINE __attribute__((noinline))
#else
#define BMS_CORE_NOINLINE
#endif

/* Charger balance-lead skew (BmsCore_CorrectSkew): a cell this far from the pack median joins
 * a run; a run is skew only with two adjacent cells this far from it in opposite directions,
 * and only while the chart is in Charge or CC3 shows at least this charge current. */
#define BMS_CORE_SKEW_MEMBER_MV   (25)
#define BMS_CORE_SKEW_STRONG_MV   (150)
#define BMS_CORE_SKEW_CHARGE_MA   (50)

#define BMS_CORE_CHART_STANDBY    (0u)
#define BMS_CORE_CHART_DISCHARGE  (2u)
#define BMS_CORE_CHART_CHARGE     (3u)
#define BMS_CORE_CHART_SLEEP      (11u)
#define BMS_CORE_CHART_STORAGE    (12u)
#if (BMS_SW1_TEST_CMD_ENABLED == 1)
#define BMS_CORE_CONFIRM_HOLD_S         (3u)
#define BMS_CORE_SW1_CONFIRM_TIMEOUT_TK (400u) /* 4 s safety timeout for simulated SW1 confirm */
#endif

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

/** @brief Debounce and wake-isolation state machine for push button SW1. */
typedef enum
{
    BMSCORE_BTN_IDLE = 0u,
    BMSCORE_BTN_DEBOUNCE,
    BMSCORE_BTN_WAKE_HOLD,
    BMSCORE_BTN_DISPLAY_HOLD
} BmsCore_BtnState_t;

/** @brief Staged cell-balancing state machine states. */
typedef enum
{
    BMSCORE_BAL_IDLE = 0u,
    BMSCORE_BAL_ACTIVE,
    BMSCORE_BAL_PASSIVE
} BmsCore_BalStage_t;

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static ClockP_Struct          BmsCore_stClock;
static SwiP_Struct            BmsCore_stSwi;
static bool                   BmsCore_bRunning;
static uint32_t               BmsCore_u32ClockPeriod;
static uint64_t               BmsCore_u64StartTicks;
static bool                   BmsCore_bWaiting;
static bool                   BmsCore_bLowPowerWanted;
static volatile uint32_t      BmsCore_u32Waits;
static GPIO_PinConfig         BmsCore_u32AlertConfig;
static bool                   BmsCore_bAlertParked;
static volatile bool          BmsCore_bConnected;
static volatile uint32_t      BmsCore_u32Tick;
static volatile uint8_t       BmsCore_u8TickWraps;
static volatile uint32_t      BmsCore_u32AlertEdges;

/* SW1 button state machine variables. */
static BmsCore_BtnState_t     BmsCore_eBtnState = BMSCORE_BTN_IDLE;
static volatile uint16_t      BmsCore_u16ButtonSeconds;
static volatile uint32_t      BmsCore_u32DisplayPressMs;
static volatile uint32_t      BmsCore_u32ButtonPresses;
static uint32_t               BmsCore_u32BtnChangeTick;
static uint32_t               BmsCore_u32BtnPressedTick;
static uint32_t               BmsCore_u32WakeTick;
static volatile uint16_t      BmsCore_u16HoldSeconds; /* SW1 held, s, for any press (wake ones too) */
static bool                   BmsCore_bRawPressed;
static bool                   BmsCore_bWakePending;

/* Seqlock snapshot protection. */
static volatile uint32_t      BmsCore_u32Seq;
static volatile bool          BmsCore_bHaveReading;
static BmsAfe_Reading         BmsCore_stSnapshot;    /* trimmed/NTC-adjusted reading published by SWI */

/* DIO23 charge cutoff state (starts High at boot per SysConfig). */
static bool                   BmsCore_bChargeBlocked;
static bool                   BmsCore_bChargeRequested = true;
static volatile bool          BmsCore_bChargeHigh      = true;
static uint32_t               BmsCore_u32CycleTick;   /* tick of the last completed AFE cycle     */
static volatile bool          BmsCore_bAfeLost;       /* no AFE cycle for BMS_CORE_AFE_LOST_TICKS */
static uint8_t                BmsCore_u8CutAfe;       /* BMS_CORE_CUT_CELL_OV / _OCC from the AFE */
static volatile uint8_t       BmsCore_u8CutReasons;   /* BMS_CORE_CUT_* while DIO23 is Low        */

/* Charge temperature window on all six thermistors (SWI reads, the BLE task writes with
 * interrupts off). Defaults match BmsThresholds_Defaults and the AFE OTC delay. */
static int16_t                BmsCore_s16OtTripDc  = 600;
static int16_t                BmsCore_s16OtClearDc = 550;
static int16_t                BmsCore_s16UtTripDc  = 0;
static int16_t                BmsCore_s16UtClearDc = 50;
static uint32_t               BmsCore_u32TempDelayTicks = 10000u / BMS_CORE_TICK_MS; /* open or shorted sensor */
static uint32_t               BmsCore_u32OtDetectTicks   = 10u * BMS_CORE_TICKS_PER_SEC;
static uint32_t               BmsCore_u32OtRecoveryTicks = 10u * BMS_CORE_TICKS_PER_SEC;
static uint32_t               BmsCore_u32UtDetectTicks   = 10u * BMS_CORE_TICKS_PER_SEC;
static uint32_t               BmsCore_u32UtRecoveryTicks = 10u * BMS_CORE_TICKS_PER_SEC;
static volatile uint8_t       BmsCore_u8NtcOpen;      /* bit n: ntcDc[n] open circuit             */
static volatile uint8_t       BmsCore_u8NtcShort;     /* bit n: ntcDc[n] short circuit            */
static volatile uint8_t       BmsCore_u8NtcOver;      /* bit n: ntcDc[n] charge overtemperature   */
static volatile uint8_t       BmsCore_u8NtcUnder;     /* bit n: ntcDc[n] charge undertemperature  */
static uint8_t                BmsCore_au8NtcPending[BMS_AFE_NTC_COUNT]; /* state it is heading to */
static uint32_t               BmsCore_au32NtcSince[BMS_AFE_NTC_COUNT];  /* tick it started heading */

/* Exact 1 mV software recovery state for AFE-quantized COV/CUV flags:
 * - BQ76907 (6S): 0x9035/0x9031 hysteresis steps are 50/100/200 mV (min 50 mV).
 * - BQ76952 (14S): 0x9278/0x9275 step in 50.6 mV and 0x927C/0x927B clamp to >= 101.2 mV. */
typedef struct
{
    bool     bTiming;
    bool     bRecovered;
    uint32_t u32SinceTick;
} BmsCore_HwRecover_t;

static uint16_t               BmsCore_u16CovTripMv         = 4400u;
static uint16_t               BmsCore_u16CovClearMv        = 4350u;
static uint16_t               BmsCore_u16CuvTripMv         = 2800u;
static uint16_t               BmsCore_u16CuvClearMv        = 3000u;
static uint32_t               BmsCore_u32ProtRecoveryTicks = 10000u / BMS_CORE_TICK_MS;
static BmsCore_HwRecover_t    BmsCore_stCovRecov;
static BmsCore_HwRecover_t    BmsCore_stCuvRecov;

/* Firmware Pack OV / UV state (BQ76952 lacks hardware pack-voltage protection registers). */
typedef struct
{
    bool     bActive;
    uint8_t  u8Pending;
    uint32_t u32SinceTick;
} BmsCore_PackDebounce_t;

static uint32_t               BmsCore_u32PackOvTripMv  = 52800u;
static uint32_t               BmsCore_u32PackOvClearMv = 52200u;
static uint32_t               BmsCore_u32PackUvTripMv  = 33600u;
static uint32_t               BmsCore_u32PackUvClearMv = 36000u;
static uint32_t               BmsCore_u32PackOvTicks   = 6700u / BMS_CORE_TICK_MS;
static uint32_t               BmsCore_u32PackUvTicks   = 6700u / BMS_CORE_TICK_MS;
static uint32_t               BmsCore_u32CovDelayTicks = 6700u / BMS_CORE_TICK_MS;
static uint32_t               BmsCore_u32CuvDelayTicks = 6700u / BMS_CORE_TICK_MS;
static int32_t                BmsCore_s32OccTripMa     = 35000;
static int32_t                BmsCore_s32OcdTripMa     = 110000;
static uint32_t               BmsCore_u32CurrentCycle; /* CC3 reading already checked            */
static volatile uint32_t      BmsCore_u32CurrentActiveMask;
static BmsCore_PackDebounce_t BmsCore_stOcc;
static BmsCore_PackDebounce_t BmsCore_stOcd;
static BmsCore_PackDebounce_t BmsCore_stNtcLost;       /* an enabled thermistor is open or short  */
static BmsCore_PackDebounce_t BmsCore_stCovSw;
static BmsCore_PackDebounce_t BmsCore_stCuvSw;
static volatile uint32_t      BmsCore_u32SwVoltActiveMask;
static BmsCore_PackDebounce_t BmsCore_stPackOv;
static BmsCore_PackDebounce_t BmsCore_stPackUv;
static volatile uint32_t      BmsCore_u32PackActiveMask;
static volatile uint32_t      BmsCore_u32NtcActiveMask;
static volatile uint32_t      BmsCore_u32PackLatchedMask;
static volatile uint32_t      BmsCore_u32PackFaultEdges;
static volatile uint32_t      BmsCore_u32PackFaultClearEdges;
/* Faults that rose or cleared, each with the reading that showed it (oldest first, a ring). */
static BmsCore_FaultEvent     BmsCore_astFaultEv[BMS_CORE_FAULT_EVENTS];
static uint8_t                BmsCore_u8FaultEvHead;
static uint8_t                BmsCore_u8FaultEvCount;

/* Early warning thresholds (from BmsConfig, SWI reads, BLE task writes under IRQ lock). */
#define BMS_CORE_WARN_CELL_HYST_MV (10)
#define BMS_CORE_WARN_TEMP_HYST_DC (10)
#define BMS_CORE_WARN_PACK_HYST_MV (100u)
#define BMS_CORE_WARN_COUNT        (6u)
static uint16_t               BmsCore_u16CovWarnMv       = 4360u;
static uint16_t               BmsCore_u16CuvWarnMv       = 3000u;
static int16_t                BmsCore_s16OtWarnDc        = 550;
static int16_t                BmsCore_s16UtWarnDc        = 50;
static uint32_t               BmsCore_u32PovWarnMv       = 52320u;
static uint32_t               BmsCore_u32PuvWarnMv       = 36000u;
static uint32_t               BmsCore_u32WarnDetectTicks   = 2000u / BMS_CORE_TICK_MS;
static uint32_t               BmsCore_u32WarnRecoveryTicks = 2000u / BMS_CORE_TICK_MS;
static BmsCore_PackDebounce_t BmsCore_astWarnDebounce[BMS_CORE_WARN_COUNT];
static volatile uint8_t       BmsCore_u8WarnMask;
static volatile bool          BmsCore_bActiveFault;

/* Runtime cell and pack voltage trims from BmsConfig (SWI reads, BLE task writes under IRQ lock). */
static int16_t                BmsCore_as16CellOffsetMv[BMS_AFE_CHANNELS];
static int16_t                BmsCore_s16PackOffsetMv;
static int8_t                 BmsCore_as8NtcOffsetC[BMS_AFE_NTC_COUNT];
static uint8_t                BmsCore_u8NtcEnabledMask = BMS_AFE_NTC_ALL_MASK;

/* Storage and cell-balancing state machine variables. */
static uint32_t               BmsCore_u32StorageDelayTicks;
static uint32_t               BmsCore_u32SleepStartedTick;
static uint16_t               BmsCore_u16StorageTargetMv;
static uint16_t               BmsCore_u16BalanceFloorMv;
static bool                   BmsCore_bTimingStorage;
static bool                   BmsCore_bStorageDue;
static bool                   BmsCore_bStorage;      /* latched Storage state (SWI only)          */
static bool                   BmsCore_bManualStorage; /* started by command: independent of autoStorageMinutes */
static volatile bool          BmsCore_bStorageStart;  /* command waiting for the next reading     */
static volatile bool          BmsCore_bStorageStop;
static bool                   BmsCore_bStorageBleed; /* Storage is draining a cell: stay awake    */
#if (BMS_SW1_TEST_CMD_ENABLED == 1)
static volatile bool          BmsCore_bSw1ConfirmPending;
static volatile uint32_t      BmsCore_u32Sw1ConfirmTick;
#endif

/* Standby passive levelling (SWI only, thresholds set from the BLE task). */
static uint16_t               BmsCore_u16LevelStartMv;
static uint16_t               BmsCore_u16LevelStopMv;
static bool                   BmsCore_bLevelling;
static uint8_t                BmsCore_u8LevelConfirm;
static uint8_t                BmsCore_u8StopConfirm;
static bool                   BmsCore_bBalPaused;     /* a fault or a temperature interrupted it: go on after it */
static bool                   BmsCore_bPausedActive;  /* ... it was the active balancer                          */
static bool                   BmsCore_bBalTempHold;   /* out of the balancing temperatures (hysteresis)          */
static uint32_t               BmsCore_u32BalPauseTick;

static uint16_t               BmsCore_u16BalMask;    /* last mask requested from the AFE          */
static bool                   BmsCore_bDieHot;       /* AFE die too hot to balance (hysteresis)   */

/* A BMS fault keeps the board awake (SWI only). */
static bool                   BmsCore_bAwakeHold;

/* Current sensor check (SWI only). */
static bool                   BmsCore_bSensorFault;
static bool                   BmsCore_bSensorZero;     /* no current since u32SensorZeroTick      */
static bool                   BmsCore_bSensorBase;     /* s32SensorBaseMv is set                  */
static uint8_t                BmsCore_u8SensorHigh;
static uint8_t                BmsCore_u8SensorReal;
static int32_t                BmsCore_s32SensorBaseMv;
static uint32_t               BmsCore_u32SensorZeroTick;
static uint32_t               BmsCore_u32SensorBaseTick;

/* Shutdown voltage. */
static uint16_t               BmsCore_u16ShutdownMv;   /* 0 = off */
static BmsCore_PackDebounce_t BmsCore_stShutdown;
static volatile uint8_t       BmsCore_u8ShutdownTries;

static volatile bool          BmsCore_bPressSeen;      /* u32PressTick is set */
static volatile uint32_t      BmsCore_u32PressTick;

static BmsCore_BalStage_t     BmsCore_eBalStage = BMSCORE_BAL_IDLE;
static uint8_t                BmsCore_u8ActiveStartMv;
static uint8_t                BmsCore_u8ActiveStopMv;
static uint8_t                BmsCore_u8PassiveStopMv;
static bool                   BmsCore_bActiveEnabled;
static uint32_t               BmsCore_u32BalCheckedTick;

/*============================================================================*/
/*                             BUTTON & ALERT                                 */
/*============================================================================*/

/**
 * @brief GPIO callback on falling ALERT edge while awake.
 *
 * @param[in] uIndex  GPIO pin index (unused).
 */
static void BmsCore_AlertEdgeIsr(uint_least8_t uIndex)
{
    (void)uIndex;

    if (BmsCore_u32AlertEdges < UINT32_MAX)
    {
        BmsCore_u32AlertEdges++;
    }
}

/**
 * @brief GPIO callback on falling SW1 edge to wake the BMS SWI from standby.
 *
 * @param[in] uIndex  GPIO pin index (unused).
 */
static void BmsCore_ButtonEdgeIsr(uint_least8_t uIndex)
{
    (void)uIndex;
    SwiP_post(&BmsCore_stSwi);
}

/**
 * @brief Handle a debounced SW1 press: classify as Sleep wake or display gesture.
 *
 * @param[in] u32Tick  Current 10 ms tick count.
 */
static void BmsCore_OnButtonPressed(uint32_t u32Tick)
{
    /* Anchor hold timer at the first bounce-free low edge. */
    BmsCore_u32BtnPressedTick = BmsCore_u32BtnChangeTick;
    BmsCore_u32PressTick      = u32Tick;
    BmsCore_bPressSeen        = true;

    /* While in chart Sleep, isolate SW1 as a pure wakeup/telemetry burst gesture. */
    if (BmsChart_InSleep() == true)
    {
        BmsCore_bWakePending = true;
        BmsCore_u32WakeTick  = u32Tick;
        BmsCore_eBtnState    = BMSCORE_BTN_WAKE_HOLD;
        return;
    }

    /* Otherwise record an interactive press for the UART2 SOC display. */
    BmsCore_u32DisplayPressMs = BmsCore_u32BtnPressedTick * BMS_CORE_TICK_MS;
    if (BmsCore_u32ButtonPresses < UINT32_MAX)
    {
        BmsCore_u32ButtonPresses++;
    }
    BmsCore_eBtnState = BMSCORE_BTN_DISPLAY_HOLD;
}

/**
 * @brief Whole seconds SW1 has been held since the debounced press, saturating.
 *
 * @param[in] u32Tick  Current 10 ms tick count.
 */
static uint16_t BmsCore_HeldSeconds(uint32_t u32Tick)
{
    uint32_t u32HeldS = (u32Tick - BmsCore_u32BtnPressedTick) / BMS_CORE_TICKS_PER_SEC;

    return (u32HeldS > UINT16_MAX) ? UINT16_MAX : (uint16_t)u32HeldS;
}

#define BMS_CORE_SW1_PRESSED_LEVEL (0u) /* SW1 pulls pin LOW when pressed (pull-up when released) */

static bool BmsCore_Sw1Pressed(void)
{
    return (GPIO_read(CONFIG_GPIO_PUSH_IN) == BMS_CORE_SW1_PRESSED_LEVEL);
}

/**
 * @brief Advance the SW1 debounce and wake/display state machine each 10 ms tick.
 *
 * @param[in] u32Tick  Current 10 ms tick count.
 */
static void BmsCore_StepButtonSm(uint32_t u32Tick)
{
    /* Sample active-low SW1 GPIO and restart debounce timer whenever pin state toggles. */
    bool bPressed = BmsCore_Sw1Pressed();
    bool bStable;

    if (bPressed != BmsCore_bRawPressed)
    {
        BmsCore_bRawPressed      = bPressed;
        BmsCore_u32BtnChangeTick = u32Tick;
    }

    /* Require >= 30 ms (3 ticks) of unchanged level before acting on an edge. */
    bStable = ((u32Tick - BmsCore_u32BtnChangeTick) >= BMS_CORE_BTN_DEBOUNCE_TK);

    switch (BmsCore_eBtnState)
    {
        case BMSCORE_BTN_IDLE:
            /* Wait in IDLE with hold timer zeroed until a press is seen (debounced or starting). */
            BmsCore_u16ButtonSeconds = 0u;
            BmsCore_u16HoldSeconds   = 0u;
            if ((bPressed == true) && (bStable == true))
            {
                BmsCore_OnButtonPressed(u32Tick);
            }
            else if (bPressed == true)
            {
                BmsCore_eBtnState = BMSCORE_BTN_DEBOUNCE;
            }
            break;

        case BMSCORE_BTN_DEBOUNCE:
            /* Reject transient glitches on release; promote stable low holds to active press. */
            if (bStable == false)
            {
                break;
            }
            if (bPressed == false)
            {
                BmsCore_eBtnState = BMSCORE_BTN_IDLE;
                break;
            }
            BmsCore_OnButtonPressed(u32Tick);
            break;

        case BMSCORE_BTN_WAKE_HOLD:
            /* Wake holds never count toward configuration confirmation or display presses. */
            BmsCore_u16ButtonSeconds = 0u;
            if ((bPressed == false) && (bStable == true))
            {
                BmsCore_u16HoldSeconds = 0u;
                BmsCore_eBtnState = BMSCORE_BTN_IDLE;
                break;
            }
            BmsCore_u16HoldSeconds = BmsCore_HeldSeconds(u32Tick); /* Storage exit only */
            break;

        case BMSCORE_BTN_DISPLAY_HOLD:
        default:
            /* Clear hold counter on release; otherwise expose elapsed whole seconds for config/cycle reset. */
            if ((bPressed == false) && (bStable == true))
            {
                BmsCore_u16ButtonSeconds = 0u;
                BmsCore_u16HoldSeconds   = 0u;
                BmsCore_eBtnState = BMSCORE_BTN_IDLE;
                break;
            }
            BmsCore_u16ButtonSeconds = BmsCore_HeldSeconds(u32Tick);
            BmsCore_u16HoldSeconds   = BmsCore_u16ButtonSeconds;
            break;
    }
}

/*============================================================================*/
/*                              CLOCK & STANDBY                               */
/*============================================================================*/

/**
 * @brief SWI wake callback passed to the BQ76952 driver and I2C completions.
 */
static void BmsCore_WakeSwi(void)
{
    SwiP_post(&BmsCore_stSwi);
}

/**
 * @brief Update the wrap-safe 10 ms tick counter from the 64-bit RTC-backed ClockP time.
 */
static void BmsCore_AdvanceTick(void)
{
    /* Compute exact 10 ms ticks elapsed from 64-bit RTC-backed ClockP monotonic time. */
    uint64_t u64Elapsed = (ClockP_getSystemTicks64() - BmsCore_u64StartTicks) / BmsCore_u32ClockPeriod;
    uint32_t u32Wraps   = (uint32_t)(u64Elapsed >> 32);
    /* Atomically update split wrap + low-32-bit tick words for task-context readers. */
    uintptr_t uKey      = HwiP_disable();

    BmsCore_u32Tick     = (uint32_t)u64Elapsed;
    BmsCore_u8TickWraps = (u32Wraps > 100u) ? 100u : (uint8_t)u32Wraps;
    HwiP_restore(uKey);
}

/**
 * @brief ClockP timer interrupt: advances tick count and schedules the BMS SWI.
 *
 * @param[in] uArg  Unused ClockP argument.
 */
static void BmsCore_ClockIsr(uintptr_t uArg)
{
    (void)uArg;
    BmsCore_AdvanceTick();
    SwiP_post(&BmsCore_stSwi);
}

/**
 * @brief Arm the periodic 10 ms ClockP tick for awake operation.
 */
static void BmsCore_StartPeriodicClock(void)
{
    ClockP_Handle hClock = ClockP_handle(&BmsCore_stClock);

    /* Avoid stopping/restarting when 10 ms periodic mode is already running. */
    if ((BmsCore_bWaiting == false) && (ClockP_isActive(hClock) == true))
    {
        return;
    }

    /* Reprogram ClockP for continuous 10 ms ticks during active BMS/I2C/SW1 phases. */
    ClockP_stop(hClock);
    ClockP_setPeriod(hClock, BmsCore_u32ClockPeriod);
    ClockP_setTimeout(hClock, BmsCore_u32ClockPeriod);
    ClockP_start(hClock);
    BmsCore_bWaiting = false;
}

/**
 * @brief Arm a one-shot ClockP timeout for @p u32Ticks (10 ms each) so MCU enters standby.
 *
 * @param[in] u32Ticks  Number of 10 ms ticks until next AFE cycle.
 */
static void BmsCore_WaitTicks(uint32_t u32Ticks)
{
    ClockP_Handle hClock = ClockP_handle(&BmsCore_stClock);
    /* Prevent 32-bit ClockP tick multiplication overflow on very long idle waits. */
    uint32_t u32MaxTicks = UINT32_MAX / BmsCore_u32ClockPeriod;
    uint32_t u32Capped   = (u32Ticks > u32MaxTicks) ? u32MaxTicks : u32Ticks;

    /* Switch ClockP to single one-shot alarm (period = 0) so CC2340 sleeps between AFE scans. */
    ClockP_stop(hClock);
    ClockP_setPeriod(hClock, 0u);
    ClockP_setTimeout(hClock, u32Capped * BmsCore_u32ClockPeriod);
    ClockP_start(hClock);
    BmsCore_bWaiting = true;

    if (BmsCore_u32Waits < UINT32_MAX)
    {
        BmsCore_u32Waits++;
    }
}

/**
 * @brief Park or restore the ALERT input pin for low-power standby operation.
 *
 * @param[in] bPark  True to disable buffer/pull during Sleep; false to restore interrupt.
 */
static void BmsCore_ParkAlert(bool bPark)
{
    /* Skip reconfiguration when pin state already matches target mode. */
    if (bPark == BmsCore_bAlertParked)
    {
        return;
    }

    /* Park high-Z in low power so ALERT edges cannot wake standby; restore SysConfig pull/IRQ when awake. */
    if (bPark == true)
    {
        GPIO_disableInt(CONFIG_GPIO_ALERT_IN);
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, GPIO_CFG_NO_DIR);
    }
    else
    {
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, BmsCore_u32AlertConfig);
        GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
        GPIO_enableInt(CONFIG_GPIO_ALERT_IN);
    }

    BmsCore_bAlertParked = bPark;
}

/**
 * @brief Plan the next ClockP wakeup interval (10 ms awake or one-shot standby wait).
 */
static void BmsCore_PlanClock(void)
{
    uint32_t u32IdleTicks = BmsAfe_IdleTicks(BmsCore_u32Tick);
    bool     bButtonUp    = (BmsCore_bRawPressed == false) && (BmsCore_eBtnState == BMSCORE_BTN_IDLE);
    bool     bLowPower    = BmsAfe_LowPower();

    /* Park/restore ALERT pin so autonomous interrupts cannot drain current or wake standby. */
    BmsCore_ParkAlert(bLowPower);

    /* Only switch to a long one-shot standby wait when idle, in 5 s low power, and SW1 is idle. */
    if ((bLowPower == true) && (u32IdleTicks >= BMS_CORE_MIN_WAIT) && (bButtonUp == true))
    {
        BmsCore_WaitTicks(u32IdleTicks);
        return;
    }

    /* Keep 10 ms periodic polling active for responsive AFE I2C steps and SW1 debounce. */
    BmsCore_StartPeriodicClock();
}

/*============================================================================*/
/*                        STORAGE & BALANCING STATE MACHINE                   */
/*============================================================================*/

/**
 * @brief Storage drain target: the storage voltage, never below the balancing floor.
 */
static int16_t BmsCore_StorageTargetMv(void)
{
    uint16_t u16Target = (BmsCore_u16StorageTargetMv > BmsCore_u16BalanceFloorMv) ? BmsCore_u16StorageTargetMv
                                                                                  : BmsCore_u16BalanceFloorMv;

    return (u16Target > (uint16_t)INT16_MAX) ? INT16_MAX : (int16_t)u16Target;
}

/**
 * @brief True when any populated cell reads above @p s16LimitMv.
 */
static bool BmsCore_AnyCellAbove(const BmsAfe_Reading *pstSample, int32_t s32LimitMv)
{
    uint8_t u8Ch;

    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        if (((pstSample->cellMap & (1u << u8Ch)) != 0u) && ((int32_t)pstSample->channelMv[u8Ch] > s32LimitMv))
        {
            return true;
        }
    }

    return false;
}

/**
 * @brief Leave Storage. To Standby: the chart is woken out of Sleep (SW1-like, button_time 1).
 */
static void BmsCore_LeaveStorage(bool bToStandby, uint32_t u32Tick)
{
    BmsCore_bStorage       = false;
    BmsCore_bManualStorage = false;
    BmsCore_bStorageBleed  = false;
    BmsCore_bTimingStorage = false;
    BmsCore_bStorageDue    = false;

    if ((bToStandby == true) && (BmsChart_InSleep() == true))
    {
        BmsCore_bWakePending = true;
        BmsCore_u32WakeTick  = u32Tick;
    }
}

/**
 * @brief Return true when any active AFE fault, thermistor fault, or pack fault
 *        prohibits both balancing and Storage mode (exiting Storage to Standby cleanly).
 */
static bool BmsCore_HasDisqualifyingFault(const BmsAfe_Reading *pstSample)
{
    uint8_t  u8Ssa       = pstSample->safety[1];
    uint32_t u32Afe      = pstSample->activeAfeFaults;
    bool     bCovLatched = ((pstSample->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) != 0u);

    if ((BmsCore_stCovRecov.bRecovered == true) && (bCovLatched == false))
    {
        u8Ssa  &= (uint8_t)~BMS_CORE_AFE_SSA_COV_BIT;
        u32Afe &= ~(1u << 0);
    }
    if (BmsCore_stCuvRecov.bRecovered == true)
    {
        u8Ssa  &= (uint8_t)~BMS_CORE_AFE_SSA_CUV_BIT;
        u32Afe &= ~(1u << 1);
    }

    return (u32Afe != 0u) ||
           ((u8Ssa | pstSample->safety[3] | pstSample->safety[5]) != 0u) ||
           (BmsCore_u32PackActiveMask != 0u) ||
           (BmsCore_u32SwVoltActiveMask != 0u) ||
           (BmsCore_u32CurrentActiveMask != 0u) ||
           (((BmsCore_u8NtcOver | BmsCore_u8NtcUnder) & BmsCore_u8NtcEnabledMask) != 0u);
}

/**
 * @brief Step the Storage state and set @p pstSample->storageActive (reported as state 12).
 *
 * Entry: chart in Sleep, disconnected, no SW1 wake pending, for autoStorageMinutes, with a
 * cell more than BMS_CORE_STORAGE_HYST_MV above the target; or at once by command from Standby
 * or Sleep (BmsCore_RequestStorage), connected or not and with autoStorageMinutes 0 too.
 * Exits: the stop command, SW1 held 10 s, every cell at or below the target, or automatic
 * Storage disabled while it runs (all to Standby); the chart in any
 * state but Sleep/Standby, e.g. Charge or Discharge (that state then shows). A connection
 * does not end Storage.
 *
 * @param[in,out] pstSample  Current reading snapshot.
 * @param[in]     u32Tick    Current 10 ms tick.
 */
static void BmsCore_EvalStorage(BmsAfe_Reading *pstSample, uint32_t u32Tick)
{
    int16_t s16TargetMv = BmsCore_StorageTargetMv();
    uint8_t u8State     = pstSample->model.batteryState;
    bool    bEligible;
    bool    bStart      = BmsCore_bStorageStart;
    bool    bStop       = BmsCore_bStorageStop;

    BmsCore_bStorageStart = false; /* a command counts for this reading only */
    BmsCore_bStorageStop  = false;

    if (BmsCore_bStorage == true)
    {
        BmsCore_bManualStorage = (BmsCore_bManualStorage == true) || (bStart == true);

        if (bStop == true)
        {
            BmsCore_LeaveStorage(true, u32Tick);
        }
        else if (pstSample->model.sampleValid == false)
        {
            /* no trustworthy state or cells this cycle: hold Storage, balancing is gated off */
        }
        else if (BmsCore_HasDisqualifyingFault(pstSample) == true)
        {
            BmsCore_LeaveStorage(true, u32Tick);
        }
        else if ((u8State != BMS_CORE_CHART_SLEEP) && (u8State != BMS_CORE_CHART_STANDBY))
        {
            BmsCore_LeaveStorage(false, u32Tick); /* charger or load: the chart's state shows */
        }
        else if ((BmsCore_u16HoldSeconds >= BMS_CORE_STORAGE_EXIT_S) ||
                 ((BmsCore_u32StorageDelayTicks == 0u) && (BmsCore_bManualStorage == false)) ||
                 (BmsCore_AnyCellAbove(pstSample, s16TargetMv) == false))
        {
            BmsCore_LeaveStorage(true, u32Tick);
        }
        else
        {
            /* still draining toward the target */
        }

        pstSample->storageActive = BmsCore_bStorage;
        return;
    }

    if ((bStart == true) && (pstSample->model.sampleValid == true) &&
        ((u8State == BMS_CORE_CHART_STANDBY) || (u8State == BMS_CORE_CHART_SLEEP)) &&
        (BmsCore_HasDisqualifyingFault(pstSample) == false) &&
        (BmsCore_AnyCellAbove(pstSample, (int32_t)s16TargetMv + BMS_CORE_STORAGE_HYST_MV) == true))
    {
        BmsCore_bStorage         = true;
        BmsCore_bManualStorage   = true;
        pstSample->storageActive = true;
        return;
    }

    /* Automatic Storage requires delay > 0, valid model, zero active faults, SLEEP, disconnected, no SW1 wake. */
    bEligible = (BmsCore_u32StorageDelayTicks != 0u) && (pstSample->model.sampleValid == true) &&
                (BmsCore_HasDisqualifyingFault(pstSample) == false) &&
                (u8State == BMS_CORE_CHART_SLEEP) && (BmsCore_bConnected == false) &&
                (BmsCore_bWakePending == false);

    pstSample->storageActive = false;

    /* Reset storage timer cleanly whenever any precondition drops out. */
    if (bEligible == false)
    {
        BmsCore_bTimingStorage = false;
        BmsCore_bStorageDue    = false;
        return;
    }

    /* Latch Sleep start timestamp, then arm bStorageDue once autoStorageMinutes elapses. */
    if (BmsCore_bTimingStorage == false)
    {
        BmsCore_u32SleepStartedTick = u32Tick;
        BmsCore_bTimingStorage      = true;
    }
    else if ((u32Tick - BmsCore_u32SleepStartedTick) >= BmsCore_u32StorageDelayTicks)
    {
        BmsCore_bStorageDue = true;
    }

    /* Enter Storage once due if a populated cell is clearly above the target (no re-entry on noise). */
    if ((BmsCore_bStorageDue == true) &&
        (BmsCore_AnyCellAbove(pstSample, (int32_t)s16TargetMv + BMS_CORE_STORAGE_HYST_MV) == true))
    {
        BmsCore_bStorage         = true;
        pstSample->storageActive = true;
    }
}

#if BMS_PASSIVE_BALANCER_ENABLED
/**
 * @brief Exclude adjacent populated cell channels around @p u8BestCh per TRM 10.1 / SLUAA81.
 *
 * @param[in]     u16CellMap    Populated VC channel bitmask.
 * @param[in]     u8BestCh      Selected channel index.
 * @param[in,out] pu16Excluded  Exclusion bitmask updated with @p u8BestCh and its neighbors.
 */
static void BmsCore_ExcludeNeighbors(uint16_t u16CellMap, uint8_t u8BestCh, uint16_t *pu16Excluded)
{
    int16_t s16Idx;
    uint16_t u16Bit = (uint16_t)(1u << u8BestCh);

    /* Exclude selected cell itself so it is not picked twice. */
    *pu16Excluded |= u16Bit;

    /* Walk down to find and exclude immediate populated lower neighbor (skips shorted VC13/14). */
    for (s16Idx = (int16_t)u8BestCh - 1; s16Idx >= 0; s16Idx--)
    {
        if ((u16CellMap & (uint16_t)(1u << (uint8_t)s16Idx)) != 0u)
        {
            *pu16Excluded |= (uint16_t)(1u << (uint8_t)s16Idx);
            break;
        }
    }

    /* Walk up to find and exclude immediate populated upper neighbor. */
    for (s16Idx = (int16_t)u8BestCh + 1; s16Idx < (int16_t)BMS_AFE_CHANNELS; s16Idx++)
    {
        if ((u16CellMap & (uint16_t)(1u << (uint8_t)s16Idx)) != 0u)
        {
            *pu16Excluded |= (uint16_t)(1u << (uint8_t)s16Idx);
            break;
        }
    }
}

/**
 * @brief Select up to @p u8MaxCells non-adjacent populated cells above @p s16ThresholdMv.
 *
 * Highest first (TRM 10.1 / SLUAA81: non-adjacent cells, a bounded number at once for the
 * AFE's dissipation). A cell that is bleeding now ranks BMS_CORE_BAL_HOLD_MV higher, so it
 * keeps its slot until it reaches the threshold or another cell is clearly higher: a few
 * mV of measurement noise never swaps cells (or rewrites 0x0083) from one cycle to the next.
 *
 * @param[in] pstSample       Current AFE reading snapshot.
 * @param[in] s16ThresholdMv  A cell bleeds only while strictly above this voltage (mV).
 * @param[in] u8MaxCells      Most cells bleeding at once.
 *
 * @return 16-bit VC channel bitmask for CB_ACTIVE_CELLS (0x0083).
 */
static uint16_t BmsCore_SelectPassiveMask(const BmsAfe_Reading *pstSample, int16_t s16ThresholdMv, uint8_t u8MaxCells)
{
    uint16_t u16Mask     = 0u;
    uint16_t u16Excluded = 0u;
    uint8_t  u8Pass;

    for (u8Pass = 0u; u8Pass < u8MaxCells; u8Pass++)
    {
        int8_t  s8BestCh   = -1;
        int32_t s32BestRank = INT32_MIN;
        uint8_t u8Ch;

        /* Scan only populated, unexcluded VC channels strictly above threshold. */
        for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
        {
            uint16_t u16Bit     = (uint16_t)(1u << u8Ch);
            bool     bCandidate = ((pstSample->cellMap & (uint16_t)(~u16Excluded) & u16Bit) != 0u) &&
                              (pstSample->channelMv[u8Ch] > s16ThresholdMv);
            int32_t  s32Rank    = (int32_t)pstSample->channelMv[u8Ch] +
                              (((BmsCore_u16BalMask & u16Bit) != 0u) ? BMS_CORE_BAL_HOLD_MV : 0);

            if ((bCandidate == true) && (s32Rank > s32BestRank))
            {
                s32BestRank = s32Rank;
                s8BestCh    = (int8_t)u8Ch;
            }
        }

        if (s8BestCh < 0)
        {
            break;
        }

        /* Add chosen channel and mask out adjacent populated channels on the next pass. */
        u16Mask |= (uint16_t)(1u << (uint8_t)s8BestCh);
        BmsCore_ExcludeNeighbors(pstSample->cellMap, (uint8_t)s8BestCh, &u16Excluded);
    }

    return u16Mask;
}
#endif

/**
 * @brief Request a CB_ACTIVE_CELLS mask from the AFE driver and remember it (the cells that
 *        hold their slot in BmsCore_SelectPassiveMask).
 */
static void BmsCore_RequestMask(uint16_t u16Mask)
{
    BmsCore_u16BalMask = u16Mask;
    BmsAfe_RequestBalance(u16Mask);
}

/**
 * @brief Drive or inhibit the external active-balancer enable GPIO (DIO10).
 *
 * @param[in] bEnable  True to assert active balancer enable (only if fitted).
 */
static void BmsCore_SetActiveEnable(bool bEnable)
{
    /* Avoid redundant GPIO writes when enable state has not transitioned. */
    if (bEnable == BmsCore_bActiveEnabled)
    {
        return;
    }

    /* Drive external active-balancer enable only on fitted hardware variants. */
#if BMS_ACTIVE_BALANCER_FITTED
    GPIO_write(CONFIG_GPIO_CELL_EN, bEnable ? 1u : 0u);
#endif
    BmsCore_bActiveEnabled = bEnable;
}

/**
 * @brief End Standby levelling and release the chart's pas_bal_en (Sleep allowed again).
 */
static void BmsCore_StopLevelling(void)
{
    BmsCore_bLevelling     = false;
    BmsCore_u8LevelConfirm = 0u;
    BmsCore_u8StopConfirm  = 0u;
    BmsChart_SetPassiveBalancing(false);
}

/**
 * @brief Immediately stop all active and passive cell balancing.
 */
static void BmsCore_StopBalance(void)
{
    BmsCore_SetActiveEnable(false);
    BmsCore_eBalStage     = BMSCORE_BAL_IDLE;
    BmsCore_bStorageBleed = false;
    BmsCore_StopLevelling();
    BmsCore_RequestMask(0u);
}

/** @brief Count the cycles @p bLimit holds in a row; true once it held for 1 s. */
static bool BmsCore_Confirmed(uint8_t *pu8Count, bool bLimit)
{
    if (bLimit == false)
    {
        *pu8Count = 0u;
        return false;
    }
    if (*pu8Count < BMS_CORE_LEVEL_CONFIRM)
    {
        (*pu8Count)++;
    }
    return (*pu8Count >= BMS_CORE_LEVEL_CONFIRM);
}

/** @brief The stop limit in use: as set, at least 5 mV (measurement noise). */
static uint16_t BmsCore_StopLimit(uint16_t u16StopMv)
{
    return (u16StopMv < BMS_CORE_LEVEL_MIN_STOP_MV) ? (uint16_t)BMS_CORE_LEVEL_MIN_STOP_MV : u16StopMv;
}

/**
 * @brief Standby levelling only: stop at <= 10.0 or >= 60.0 degC, go on from 12.0 .. 55.0 degC,
 *        so that a sensor at a limit does not switch the balancing on and off.
 */
static bool BmsCore_BalTempOk(const BmsAfe_Reading *pstSample)
{
    bool    bOut  = false;
    bool    bBack = true;
    uint8_t u8Ch;

    for (u8Ch = 0u; u8Ch < BMS_AFE_NTC_COUNT; u8Ch++)
    {
        int16_t s16Dc = pstSample->ntcDc[u8Ch];

        if ((BmsCore_u8NtcEnabledMask & (uint8_t)(1u << u8Ch)) != 0u)
        {
            bOut  = bOut || (s16Dc <= BMS_CORE_BAL_MIN_TEMP_DC) || (s16Dc >= BMS_CORE_BAL_MAX_TEMP_DC);
            bBack = bBack && (s16Dc >= BMS_CORE_BAL_WARM_DC) && (s16Dc <= BMS_CORE_BAL_COOL_DC);
        }
    }

    BmsCore_bBalTempHold = bOut || ((BmsCore_bBalTempHold == true) && (bBack == false));
    return (BmsCore_bBalTempHold == false);
}

/**
 * @brief Not safe to balance now: stop at once. One that was running is remembered, and Standby is
 *        held for up to 30 min, so that it goes on by itself once the fault or temperature is gone.
 *        Not with an undervoltage: that pack must go to Sleep.
 */
static void BmsCore_PauseBalance(uint32_t u32Tick)
{
    if ((BmsCore_eBalStage != BMSCORE_BAL_IDLE) || (BmsCore_bLevelling == true))
    {
        BmsCore_bBalPaused      = true;
        BmsCore_bPausedActive   = (BmsCore_eBalStage == BMSCORE_BAL_ACTIVE);
        BmsCore_u32BalPauseTick = u32Tick;
    }
    if (((u32Tick - BmsCore_u32BalPauseTick) >= BMS_CORE_BAL_PAUSE_TICKS) || (BmsCore_stCuvSw.bActive == true) ||
        (BmsCore_stPackUv.bActive == true))
    {
        BmsCore_bBalPaused = false;
    }

    BmsCore_StopBalance();
    BmsChart_SetPassiveBalancing(BmsCore_bBalPaused);
}

/**
 * @brief Verify every configured temperature sensor (1..6) is connected, valid, fault-free,
 *        and within safe balancing thermal bounds (10.0 .. 60.0 degC).
 */
static bool BmsCore_AreNtcsSafeForBalance(const BmsAfe_Reading *pstSample)
{
    uint8_t u8Mask       = BmsCore_u8NtcEnabledMask;
    uint8_t u8FaultMask  = (uint8_t)(BmsCore_u8NtcOver | BmsCore_u8NtcUnder |
                                     BmsCore_u8NtcOpen | BmsCore_u8NtcShort);
    uint8_t u8Ch;

    if ((u8Mask == 0u) || ((u8FaultMask & u8Mask) != 0u))
    {
        return false;
    }

    for (u8Ch = 0u; u8Ch < BMS_AFE_NTC_COUNT; u8Ch++)
    {
        if ((u8Mask & (uint8_t)(1u << u8Ch)) != 0u)
        {
            if ((pstSample->ntcDc[u8Ch] <= BMS_CORE_BAL_MIN_TEMP_DC) ||
                (pstSample->ntcDc[u8Ch] >= BMS_CORE_BAL_MAX_TEMP_DC))
            {
                return false;
            }
        }
    }

    return true;
}

/**
 * @brief Validate pack safety and cell extrema prior to cell balancing.
 *
 * @param[in]  pstSample  Current AFE reading snapshot.
 * @param[out] ps16MinMv  Minimum populated cell voltage (mV).
 * @param[out] ps16MaxMv  Maximum populated cell voltage (mV).
 *
 * @return true if balancing conditions are safe and cell bounds are valid.
 */
static bool BmsCore_IsBalanceSafe(const BmsAfe_Reading *pstSample, int16_t *ps16MinMv, int16_t *ps16MaxMv)
{
    int16_t s16Min = INT16_MAX;
    int16_t s16Max = 0;
    uint8_t u8Ch;

    /* Balance only with verified AFE configuration, valid configured NTCs (1..6) within 10..60 C,
     * zero NTC faults, DIO23 not cut off, and zero active safety faults. */
    if ((pstSample->model.sampleValid == false) ||
        (pstSample->cellMap == 0u) ||
        ((pstSample->configFlags & BMS_AFE_CFG_VERIFIED) == 0u) ||
        (pstSample->ntcMeasured == false) ||
        (BmsCore_AreNtcsSafeForBalance(pstSample) == false) ||
        (BmsCore_bChargeBlocked == true) ||
        (BmsCore_HasDisqualifyingFault(pstSample) == true))
    {
        return false;
    }

    /* Compute min/max across populated channels and abort on open wire or a cell at the COV trip. */
    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        int16_t s16Mv;

        if ((pstSample->cellMap & (1u << u8Ch)) == 0u)
        {
            continue;
        }

        s16Mv = pstSample->channelMv[u8Ch];
        if ((s16Mv <= 0) || (s16Mv >= (int16_t)BmsCore_u16CovTripMv))
        {
            return false;
        }

        s16Min = (s16Mv < s16Min) ? s16Mv : s16Min;
        s16Max = (s16Mv > s16Max) ? s16Mv : s16Max;
    }

    /* Guard against empty/corrupt bounds before publishing min/max out parameters. */
    if (s16Max < s16Min)
    {
        return false;
    }

    *ps16MinMv = s16Min;
    *ps16MaxMv = s16Max;
    return true;
}

#if BMS_ACTIVE_BALANCER_FITTED
/**
 * @brief Staged Active -> Passive balancing (active balancer fitted). Awake in Standby only.
 *
 * @param[in] pstSample  Current AFE reading snapshot (safety already checked).
 * @param[in] s16MinMv   Lowest populated cell, mV.
 * @param[in] s16MaxMv   Highest populated cell, mV.
 */
static void BmsCore_StepStaged(const BmsAfe_Reading *pstSample, int16_t s16MinMv, int16_t s16MaxMv)
{
    uint16_t u16DeltaMv  = (uint16_t)((int32_t)s16MaxMv - (int32_t)s16MinMv);
    uint16_t u16PassStop = BmsCore_StopLimit(BmsCore_u8PassiveStopMv);
    uint16_t u16ActStop  = BmsCore_u8ActiveStopMv;
    uint16_t u16ActStart = BmsCore_u8ActiveStartMv;
    uint16_t u16Start    = BmsCore_u16LevelStartMv;
    uint16_t u16Mask     = 0u;
    bool     bUp;
    bool     bDown;

    /* Require valid monotonic thresholds and floor voltage above minimum threshold. */
    if ((s16MinMv <= (int16_t)BmsCore_u16BalanceFloorMv) ||
        (BmsCore_u8PassiveStopMv == 0u) ||
        (BmsCore_u8ActiveStartMv <= BmsCore_u8ActiveStopMv) ||
        (BmsCore_u8ActiveStopMv <= BmsCore_u8PassiveStopMv) ||
        (BmsCore_u16LevelStartMv <= u16PassStop))
    {
        BmsCore_bBalPaused = false;
        BmsCore_StopBalance();
        return;
    }

    /* One that a fault interrupted goes on where it was: down to its stop limit, not only from the start limit. */
    if (BmsCore_bBalPaused == true)
    {
        u16Start = (uint16_t)(u16PassStop + 1u);
        if (BmsCore_bPausedActive == true)
        {
            u16ActStart = (uint16_t)(u16ActStop + 1u);
        }
    }

    /* Step Active (high delta, EN HIGH) -> Passive (medium delta) -> Idle (converged). Every limit must
     * hold for 1 s; between a stop and its start limit nothing changes. */
    switch (BmsCore_eBalStage)
    {
        case BMSCORE_BAL_ACTIVE:
            if (BmsCore_Confirmed(&BmsCore_u8StopConfirm, u16DeltaMv <= u16ActStop) == true)
            {
                BmsCore_u8StopConfirm = 0u;
                BmsCore_eBalStage     = (u16DeltaMv <= u16PassStop) ? BMSCORE_BAL_IDLE : BMSCORE_BAL_PASSIVE;
            }
            break;

        case BMSCORE_BAL_PASSIVE:
            bUp   = BmsCore_Confirmed(&BmsCore_u8LevelConfirm, u16DeltaMv >= u16ActStart);
            bDown = BmsCore_Confirmed(&BmsCore_u8StopConfirm, u16DeltaMv <= u16PassStop);
            if (bUp == true)
            {
                /* To Active only after confirming that the passive FETs are completely off. */
                BmsCore_RequestMask(0u);
                BmsCore_eBalStage = (BmsAfe_PassiveOff() == true) ? BMSCORE_BAL_ACTIVE : BMSCORE_BAL_IDLE;
            }
            else if (bDown == true)
            {
                BmsCore_u8StopConfirm = 0u;
                BmsCore_eBalStage     = BMSCORE_BAL_IDLE;
            }
            else
            {
                /* goes on */
            }
            break;

        case BMSCORE_BAL_IDLE:
        default:
            if (u16DeltaMv < u16Start)
            {
                BmsCore_bBalPaused = false; /* converged meanwhile */
            }
            if (BmsCore_Confirmed(&BmsCore_u8LevelConfirm, (u16DeltaMv >= u16Start) || (u16DeltaMv >= u16ActStart)) == true)
            {
                if (u16DeltaMv < u16ActStart)
                {
                    BmsCore_eBalStage = BMSCORE_BAL_PASSIVE;
                }
                else
                {
                    BmsCore_RequestMask(0u);
                    if (BmsAfe_PassiveOff() == true)
                    {
                        BmsCore_eBalStage = BMSCORE_BAL_ACTIVE;
                    }
                }
                if (BmsCore_eBalStage != BMSCORE_BAL_IDLE)
                {
                    BmsCore_u8LevelConfirm = 0u;
                    BmsCore_bBalPaused     = false;
                }
            }
            break;
    }

    /* Drive GPIO active enable or update BQ76952 CB_ACTIVE_CELLS bitmask cleanly. */
    BmsCore_SetActiveEnable(BmsCore_eBalStage == BMSCORE_BAL_ACTIVE);
#if BMS_PASSIVE_BALANCER_ENABLED
    if (BmsCore_eBalStage == BMSCORE_BAL_PASSIVE)
    {
        /* At the stop limit the last cells go on for the 1 s that confirms it. */
        u16Mask = (u16DeltaMv <= u16PassStop)
                      ? BmsCore_u16BalMask
                      : BmsCore_SelectPassiveMask(pstSample, (int16_t)(s16MinMv + (int16_t)u16PassStop),
                                                  BMS_CORE_LEVEL_MAX_CELLS);
    }
#else
    (void)pstSample;
#endif
    BmsChart_SetPassiveBalancing((BmsCore_eBalStage != BMSCORE_BAL_IDLE) || (BmsCore_bBalPaused == true));
    BmsCore_RequestMask(u16Mask);
}
#endif

#if !BMS_ACTIVE_BALANCER_FITTED
/**
 * @brief Standby passive levelling (no active balancer fitted): start once the spread has been
 *        >= balStartMv for BMS_CORE_LEVEL_CONFIRM cycles, stop at <= balStopMv. Bleeds at most two
 *        non-adjacent cells more than balStopMv above the lowest cell. Called awake in Standby only.
 *
 * @param[in] pstSample  Current AFE reading snapshot (safety already checked).
 * @param[in] s16MinMv   Lowest populated cell, mV.
 * @param[in] s16MaxMv   Highest populated cell, mV.
 */
static void BmsCore_StepLevelling(const BmsAfe_Reading *pstSample, int16_t s16MinMv, int16_t s16MaxMv)
{
    uint16_t u16DeltaMv = (uint16_t)((int32_t)s16MaxMv - (int32_t)s16MinMv);
    uint16_t u16StopMv  = BmsCore_StopLimit(BmsCore_u16LevelStopMv);
    uint16_t u16StartMv = (BmsCore_bBalPaused == true) ? (uint16_t)(u16StopMv + 1u) : BmsCore_u16LevelStartMv;
    uint16_t u16Mask    = 0u;

    /* Valid thresholds, and never bleed a pack whose lowest cell is at or under the floor. */
    if ((BmsCore_u16LevelStartMv <= u16StopMv) || (s16MinMv <= (int16_t)BmsCore_u16BalanceFloorMv))
    {
        BmsCore_bBalPaused = false;
        BmsCore_StopLevelling();
        BmsCore_RequestMask(0u);
        return;
    }

    if (BmsCore_bLevelling == true)
    {
        if (BmsCore_Confirmed(&BmsCore_u8StopConfirm, u16DeltaMv <= u16StopMv) == true)
        {
            BmsCore_StopLevelling(); /* converged */
        }
    }
    else
    {
        if (u16DeltaMv < u16StartMv)
        {
            BmsCore_bBalPaused = false; /* converged meanwhile */
        }
        if (BmsCore_Confirmed(&BmsCore_u8LevelConfirm, u16DeltaMv >= u16StartMv) == true)
        {
            BmsCore_bLevelling     = true;
            BmsCore_u8LevelConfirm = 0u;
            BmsCore_bBalPaused     = false;
        }
    }

#if BMS_PASSIVE_BALANCER_ENABLED
    if (BmsCore_bLevelling == true)
    {
        u16Mask = (u16DeltaMv <= u16StopMv)
                      ? BmsCore_u16BalMask
                      : BmsCore_SelectPassiveMask(pstSample, (int16_t)(s16MinMv + (int16_t)u16StopMv),
                                                  BMS_CORE_LEVEL_MAX_CELLS);
    }
#else
    (void)pstSample;
    BmsCore_StopLevelling(); /* compiled out: never hold the chart in Standby */
#endif

    /* While levelling, the chart's pas_bal_en input keeps it in Standby (no Sleep). */
    BmsChart_SetPassiveBalancing((BmsCore_bLevelling == true) || (BmsCore_bBalPaused == true));
    BmsCore_RequestMask(u16Mask);
}
#endif

/**
 * @brief Step Storage draining, Standby levelling, or the staged Active/Passive balancer.
 *
 * Balancing runs only awake (AFE NORMAL mode, never in AFE SLEEP): Storage keeps the board
 * awake while it has a cell to drain; Standby levelling holds the chart in Standby. Every
 * other state (Sleep, Charge, Discharge, ...) requests 0x0000.
 *
 * @param[in] pstSample  Current AFE reading snapshot.
 * @param[in] u32Tick    Current 10 ms tick.
 */
static BMS_CORE_NOINLINE void BmsCore_UpdateBalanceSm(const BmsAfe_Reading *pstSample, uint32_t u32Tick)
{
    int16_t s16MinMv = 0;
    int16_t s16MaxMv = 0;
    bool    bSafe;

    BmsCore_u32BalCheckedTick = u32Tick;

    /* AFE die temperature (read every slow cycle): the bleed current heats the AFE itself. */
    if (pstSample->dieTempDc >= BMS_CORE_DIE_HOT_DC)
    {
        BmsCore_bDieHot = true;
    }
    else if (pstSample->dieTempDc <= BMS_CORE_DIE_COOL_DC)
    {
        BmsCore_bDieHot = false;
    }
    else
    {
        /* between 60 and 70 C: keep the last decision */
    }

    bSafe = (BmsCore_bDieHot == false) && (BmsCore_IsBalanceSafe(pstSample, &s16MinMv, &s16MaxMv) == true);

    /* Storage: drain cells above the target. The mask is requested even in low power; the AFE
     * driver writes it only once awake, and bStorageBleed makes the core leave low power. */
    if (pstSample->storageActive == true)
    {
        uint16_t u16Mask = 0u;

        BmsCore_SetActiveEnable(false);
        BmsCore_eBalStage  = BMSCORE_BAL_IDLE;
        BmsCore_bBalPaused = false;
        BmsCore_StopLevelling();
#if BMS_PASSIVE_BALANCER_ENABLED
        if (bSafe == true)
        {
            u16Mask = BmsCore_SelectPassiveMask(pstSample, BmsCore_StorageTargetMv(), BMS_CORE_STORAGE_MAX_CELLS);
        }
#endif
        BmsCore_bStorageBleed = (u16Mask != 0u);
        BmsCore_RequestMask(u16Mask);
        return;
    }

    BmsCore_bStorageBleed = false;

    /* Outside Storage: only awake in chart Standby, only when Standby levelling is built in. */
    if ((BMS_STANDBY_LEVELLING_ENABLED == 0) || (BmsAfe_LowPower() == true) ||
        (pstSample->model.batteryState != BMS_CORE_CHART_STANDBY))
    {
        BmsCore_bBalPaused = false; /* a charge or a load: start afresh afterwards */
        BmsCore_StopBalance();
        return;
    }

    /* ... and only when every safety gate passes. */
    if ((BmsCore_BalTempOk(pstSample) == false) || (bSafe == false))
    {
        BmsCore_PauseBalance(u32Tick);
        return;
    }

#if !BMS_ACTIVE_BALANCER_FITTED
    BmsCore_StepLevelling(pstSample, s16MinMv, s16MaxMv);
#else
    BmsCore_StepStaged(pstSample, s16MinMv, s16MaxMv);
#endif
}

/*============================================================================*/
/*                        DIO23 CHARGE PROTECTION                             */
/*============================================================================*/

/**
 * @brief Drive DIO23 from the cut that BmsCore_CheckCharge decided (u8CutAfe) and the app's request.
 */
static void BmsCore_ApplyCharge(void)
{
    uint8_t u8Cut = BmsCore_u8CutAfe;

    /* A later enable request must never undo the failed-start inhibit. */
    if (BmsCore_bRunning == false)
    {
        u8Cut |= BMS_CORE_CUT_STARTUP;
    }

    BmsCore_bChargeBlocked = (u8Cut != 0u);
    if (BmsCore_bChargeRequested == false)
    {
        u8Cut |= BMS_CORE_CUT_APP;
    }

    BmsCore_u8CutReasons = u8Cut;
    BmsCore_bChargeHigh  = (u8Cut == 0u);
    GPIO_write(CONFIG_GPIO_MOS_SW, BmsCore_bChargeHigh ? 1u : 0u);
}

static void BmsCore_StepPackDebounce(BmsCore_PackDebounce_t *pstState, bool bWantActive, uint32_t u32DelayTicks,
                                     uint32_t u32Tick);

/* Per-thermistor charge temperature state (BmsCore_au8NtcPending). */
#define BMS_CORE_NTC_OK    (0u)
#define BMS_CORE_NTC_OVER  (1u)
#define BMS_CORE_NTC_UNDER (2u)

/**
 * @brief Where one thermistor's state is heading from @p u8Now at @p s16Dc (a real reading).
 *
 * Trips at >= otTrip / <= utTrip; an active trip holds until <= otClear / >= utClear.
 */
static uint8_t BmsCore_NtcTarget(uint8_t u8Now, int16_t s16Dc)
{
    uint8_t u8Free = (s16Dc >= BmsCore_s16OtTripDc)   ? BMS_CORE_NTC_OVER
                     : (s16Dc <= BmsCore_s16UtTripDc) ? BMS_CORE_NTC_UNDER
                                                      : BMS_CORE_NTC_OK;

    if ((u8Now == BMS_CORE_NTC_OVER) && (s16Dc > BmsCore_s16OtClearDc))
    {
        return BMS_CORE_NTC_OVER; /* not cooled to the recovery limit yet */
    }
    if ((u8Now == BMS_CORE_NTC_UNDER) && (s16Dc < BmsCore_s16UtClearDc))
    {
        return BMS_CORE_NTC_UNDER; /* not warmed to the recovery limit yet */
    }
    return u8Free;
}

/** @brief How long a thermistor must ask for state @p u8Want before it leaves @p u8Now. */
static uint32_t BmsCore_NtcDelay(uint8_t u8Now, uint8_t u8Want)
{
    if (u8Want == BMS_CORE_NTC_OVER)
    {
        return BmsCore_u32OtDetectTicks;
    }
    if (u8Want == BMS_CORE_NTC_UNDER)
    {
        return BmsCore_u32UtDetectTicks;
    }
    return (u8Now == BMS_CORE_NTC_OVER) ? BmsCore_u32OtRecoveryTicks : BmsCore_u32UtRecoveryTicks;
}

/**
 * @brief Step the charge over/undertemperature check on all six thermistors.
 *
 * A thermistor reading open (<= -45.0 degC) or short (>= 140.0 degC) is not a temperature:
 * it is flagged and never trips or clears anything (a trip it already had holds). Every
 * other one must sit past a trip, or back inside a recovery limit, for the temperature
 * delay before its state changes. Readings that are not measured yet change nothing.
 *
 * @param[in] pstReading  Latest completed AFE reading snapshot.
 * @param[in] u32Tick     Current 10 ms tick.
 */
static BMS_CORE_NOINLINE void BmsCore_StepNtc(const BmsAfe_Reading *pstReading, uint32_t u32Tick)
{
    uint8_t   u8Ch;
    uint8_t   u8Open  = 0u;
    uint8_t   u8Short = 0u;
    uint8_t   u8Over  = BmsCore_u8NtcOver;
    uint8_t   u8Under = BmsCore_u8NtcUnder;
    uintptr_t uKey;
    uint8_t   u8Mask;

    if (pstReading->ntcMeasured == false) /* AFE pins not configured and verified yet */
    {
        return;
    }

    uKey   = HwiP_disable();
    u8Mask = BmsCore_u8NtcEnabledMask;
    HwiP_restore(uKey);

    for (u8Ch = 0u; u8Ch < BMS_AFE_NTC_COUNT; u8Ch++)
    {
        uint8_t u8Bit  = (uint8_t)(1u << u8Ch);
        int16_t s16Dc  = pstReading->ntcDc[u8Ch];
        uint8_t u8Now  = ((u8Over & u8Bit) != 0u)    ? BMS_CORE_NTC_OVER
                         : ((u8Under & u8Bit) != 0u) ? BMS_CORE_NTC_UNDER
                                                     : BMS_CORE_NTC_OK;
        uint8_t u8Want = u8Now;

        if ((u8Mask & u8Bit) == 0u)
        {
            u8Over  &= (uint8_t)~u8Bit;
            u8Under &= (uint8_t)~u8Bit;
            BmsCore_au8NtcPending[u8Ch] = BMS_CORE_NTC_OK;
            continue;
        }

        if (s16Dc <= BMS_AFE_NTC_OPEN_DC)
        {
            u8Open |= u8Bit;
        }
        else if (s16Dc >= BMS_AFE_NTC_SHORT_DC)
        {
            u8Short |= u8Bit;
        }
        else
        {
            u8Want = BmsCore_NtcTarget(u8Now, s16Dc);
        }

        if (u8Want == u8Now)
        {
            BmsCore_au8NtcPending[u8Ch] = u8Now; /* nothing pending: a new excursion starts fresh */
            continue;
        }
        if (BmsCore_au8NtcPending[u8Ch] != u8Want)
        {
            BmsCore_au8NtcPending[u8Ch] = u8Want; /* start (or restart) the delay */
            BmsCore_au32NtcSince[u8Ch]  = u32Tick;
        }
        if ((u32Tick - BmsCore_au32NtcSince[u8Ch]) >= BmsCore_NtcDelay(u8Now, u8Want))
        {
            u8Over  = (uint8_t)((u8Over & (uint8_t)~u8Bit) | ((u8Want == BMS_CORE_NTC_OVER) ? u8Bit : 0u));
            u8Under = (uint8_t)((u8Under & (uint8_t)~u8Bit) | ((u8Want == BMS_CORE_NTC_UNDER) ? u8Bit : 0u));
        }
    }

    BmsCore_u8NtcOpen  = u8Open;
    BmsCore_u8NtcShort = u8Short;
    BmsCore_u8NtcOver  = u8Over;
    BmsCore_u8NtcUnder = u8Under;
    /* An enabled sensor without a reading: shown, but it neither cuts the charge nor is logged. */
    BmsCore_StepPackDebounce(&BmsCore_stNtcLost, (u8Open | u8Short) != 0u, BmsCore_u32TempDelayTicks, u32Tick);

    {
        uint32_t u32NextNtc    = (((u8Over & u8Mask) != 0u) ? BMS_FAULT_OVERTEMP : 0u) |
                                 (((u8Under & u8Mask) != 0u) ? BMS_FAULT_UNDERTEMP : 0u) |
                                 ((BmsCore_stNtcLost.bActive == true) ? BMS_FAULT_NTC_LOST : 0u);
        uint32_t u32NtcRisen   = u32NextNtc & ~BmsCore_u32NtcActiveMask;
        uint32_t u32NtcCleared = BmsCore_u32NtcActiveMask & ~u32NextNtc;

        BmsCore_u32NtcActiveMask   = u32NextNtc;
        BmsCore_u32PackLatchedMask |= u32NextNtc;
        if (u32NtcRisen != 0u)
        {
            BmsCore_u32PackFaultEdges |= u32NtcRisen;
        }
        if (u32NtcCleared != 0u)
        {
            BmsCore_u32PackFaultClearEdges |= u32NtcCleared;
        }
    }
}

/* Keep a confirmed fault, but never count a missing observation as time at a limit. */
static void BmsCore_CancelPending(BmsCore_PackDebounce_t *state)
{
    state->u8Pending = state->bActive ? 1u : 0u;
}

static void BmsCore_StepPackDebounce(BmsCore_PackDebounce_t *pstState, bool bWantActive, uint32_t u32DelayTicks,
                                     uint32_t u32Tick)
{
    uint8_t u8Want = bWantActive ? 1u : 0u;
    uint8_t u8Now  = pstState->bActive ? 1u : 0u;

    if (u8Want == u8Now)
    {
        pstState->u8Pending = u8Now;
        return;
    }
    if (pstState->u8Pending != u8Want)
    {
        pstState->u8Pending    = u8Want;
        pstState->u32SinceTick = u32Tick;
    }
    if ((u32Tick - pstState->u32SinceTick) >= u32DelayTicks)
    {
        pstState->bActive = bWantActive;
    }
}

/**
 * @brief Evaluate firmware Pack OV / Pack UV from the stack voltage (0x34) with hysteresis and delays.
 *
 * Both the trips and the recoveries use it. Under BMS_CORE_PACK_MIN_MV there is no reading and
 * nothing is decided from it.
 *
 * Pack OV trips >= packOvTrip10mV * 10 mV and clears <= packOvClear10mV * 10 mV (cutting DIO23).
 * Pack UV trips <= packUvTrip10mV * 10 mV and clears >= packUvClear10mV * 10 mV (reported & blocks balancing,
 * never cuts DIO23 or wakes Sleep, matching CUV).
 */
static BMS_CORE_NOINLINE void BmsCore_StepPackVolt(const BmsAfe_Reading *pstReading, uint32_t u32Tick)
{
    uint32_t u32PackMv = pstReading->packMv;
    bool     bWantOv;
    bool     bWantUv;
    uint32_t u32NextMask;
    uint32_t u32Risen;
    uint32_t u32Cleared;

    if (u32PackMv < BMS_CORE_PACK_MIN_MV)
    {
        BmsCore_CancelPending(&BmsCore_stPackOv);
        BmsCore_CancelPending(&BmsCore_stPackUv);
        return;
    }

    bWantOv = (BmsCore_stPackOv.bActive == true) ? (u32PackMv > BmsCore_u32PackOvClearMv)
                                                 : (u32PackMv >= BmsCore_u32PackOvTripMv);
    bWantUv = (BmsCore_stPackUv.bActive == true) ? (u32PackMv < BmsCore_u32PackUvClearMv)
                                                 : (u32PackMv <= BmsCore_u32PackUvTripMv);

    BmsCore_StepPackDebounce(&BmsCore_stPackOv, bWantOv, BmsCore_u32PackOvTicks, u32Tick);
    BmsCore_StepPackDebounce(&BmsCore_stPackUv, bWantUv, BmsCore_u32PackUvTicks, u32Tick);

    u32NextMask = (BmsCore_stPackOv.bActive ? BMS_FAULT_PACK_OV : 0u) |
                  (BmsCore_stPackUv.bActive ? BMS_FAULT_PACK_UV : 0u);
    u32Risen   = u32NextMask & ~BmsCore_u32PackActiveMask;
    u32Cleared = BmsCore_u32PackActiveMask & ~u32NextMask;

    BmsCore_u32PackActiveMask   = u32NextMask;
    BmsCore_u32PackLatchedMask |= u32NextMask;
    if (u32Risen != 0u)
    {
        BmsCore_u32PackFaultEdges |= u32Risen;
    }
    if (u32Cleared != 0u)
    {
        BmsCore_u32PackFaultClearEdges |= u32Cleared;
    }
}

static void BmsCore_StepWarnBit(uint8_t u8Idx, bool bWant, uint32_t u32Tick)
{
    BmsCore_PackDebounce_t *pstState = &BmsCore_astWarnDebounce[u8Idx];
    uint32_t                u32Delay = pstState->bActive ? BmsCore_u32WarnRecoveryTicks : BmsCore_u32WarnDetectTicks;

    BmsCore_StepPackDebounce(pstState, bWant, u32Delay, u32Tick);
}

/**
 * @brief Evaluate early-warning thresholds (COV, CUV, OT, UT, POV, PUV) with detection & recovery debounce.
 */
static BMS_CORE_NOINLINE void BmsCore_StepWarnings(const BmsAfe_Reading *pstReading, uint32_t u32Tick, bool bInvalidCells)
{
    uint8_t u8Warn = 0u;
    uint8_t u8Idx;

    if (bInvalidCells)
    {
        BmsCore_CancelPending(&BmsCore_astWarnDebounce[0u]);
        BmsCore_CancelPending(&BmsCore_astWarnDebounce[1u]);
    }
    if (pstReading->packMv < BMS_CORE_PACK_MIN_MV)
    {
        BmsCore_CancelPending(&BmsCore_astWarnDebounce[4u]);
        BmsCore_CancelPending(&BmsCore_astWarnDebounce[5u]);
    }
    if (bInvalidCells == false)
    {
        int16_t s16MinMv = INT16_MAX;
        int16_t s16MaxMv = INT16_MIN;
        bool    bAnyCell = false;
        uint8_t u8Ch;

        for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
        {
            if (((pstReading->cellMap & (1u << u8Ch)) != 0u) && (pstReading->channelMv[u8Ch] > 0))
            {
                bAnyCell = true;
                if (pstReading->channelMv[u8Ch] < s16MinMv)
                {
                    s16MinMv = pstReading->channelMv[u8Ch];
                }
                if (pstReading->channelMv[u8Ch] > s16MaxMv)
                {
                    s16MaxMv = pstReading->channelMv[u8Ch];
                }
            }
        }

        if (bAnyCell == true)
        {
            int32_t s32CovClear = (int32_t)BmsCore_u16CovWarnMv - BMS_CORE_WARN_CELL_HYST_MV;
            int32_t s32CuvClear = (int32_t)BmsCore_u16CuvWarnMv + BMS_CORE_WARN_CELL_HYST_MV;
            bool    bWantCov    = BmsCore_astWarnDebounce[0u].bActive ? ((int32_t)s16MaxMv > s32CovClear)
                                                                      : ((uint16_t)s16MaxMv >= BmsCore_u16CovWarnMv);
            bool    bWantCuv    = BmsCore_astWarnDebounce[1u].bActive ? ((int32_t)s16MinMv < s32CuvClear)
                                                                      : ((uint16_t)s16MinMv <= BmsCore_u16CuvWarnMv);

            BmsCore_StepWarnBit(0u, bWantCov, u32Tick);
            BmsCore_StepWarnBit(1u, bWantCuv, u32Tick);
        }
    }

    if (pstReading->ntcMeasured == true)
    {
        bool    bAnyNtc  = false;
        int16_t s16MaxDc = INT16_MIN;
        int16_t s16MinDc = INT16_MAX;
        uint8_t u8Ch;

        for (u8Ch = 0u; u8Ch < BMS_AFE_NTC_COUNT; u8Ch++)
        {
            int16_t s16Dc = pstReading->ntcDc[u8Ch];

            if ((s16Dc > BMS_AFE_NTC_OPEN_DC) && (s16Dc < BMS_AFE_NTC_SHORT_DC))
            {
                bAnyNtc = true;
                if (s16Dc > s16MaxDc)
                {
                    s16MaxDc = s16Dc;
                }
                if (s16Dc < s16MinDc)
                {
                    s16MinDc = s16Dc;
                }
            }
        }

        if (bAnyNtc == true)
        {
            int32_t s32OtClear = (int32_t)BmsCore_s16OtWarnDc - BMS_CORE_WARN_TEMP_HYST_DC;
            int32_t s32UtClear = (int32_t)BmsCore_s16UtWarnDc + BMS_CORE_WARN_TEMP_HYST_DC;
            bool    bWantOt    = BmsCore_astWarnDebounce[2u].bActive ? ((int32_t)s16MaxDc > s32OtClear)
                                                                     : (s16MaxDc >= BmsCore_s16OtWarnDc);
            bool    bWantUt    = BmsCore_astWarnDebounce[3u].bActive ? ((int32_t)s16MinDc < s32UtClear)
                                                                     : (s16MinDc <= BmsCore_s16UtWarnDc);

            BmsCore_StepWarnBit(2u, bWantOt, u32Tick);
            BmsCore_StepWarnBit(3u, bWantUt, u32Tick);
        }
        else
        {
            BmsCore_StepWarnBit(2u, false, u32Tick);
            BmsCore_StepWarnBit(3u, false, u32Tick);
        }
    }

    if (pstReading->packMv >= BMS_CORE_PACK_MIN_MV)
    {
        uint32_t u32PackMv   = pstReading->packMv;
        uint32_t u32PovClear = (BmsCore_u32PovWarnMv > BMS_CORE_WARN_PACK_HYST_MV)
                                   ? (BmsCore_u32PovWarnMv - BMS_CORE_WARN_PACK_HYST_MV)
                                   : 0u;
        uint32_t u32PuvClear = BmsCore_u32PuvWarnMv + BMS_CORE_WARN_PACK_HYST_MV;
        bool     bWantPov    = BmsCore_astWarnDebounce[4u].bActive ? (u32PackMv > u32PovClear)
                                                                   : (u32PackMv >= BmsCore_u32PovWarnMv);
        bool     bWantPuv    = BmsCore_astWarnDebounce[5u].bActive ? (u32PackMv < u32PuvClear)
                                                                   : (u32PackMv <= BmsCore_u32PuvWarnMv);

        BmsCore_StepWarnBit(4u, bWantPov, u32Tick);
        BmsCore_StepWarnBit(5u, bWantPuv, u32Tick);
    }

    for (u8Idx = 0u; u8Idx < BMS_CORE_WARN_COUNT; u8Idx++)
    {
        if (BmsCore_astWarnDebounce[u8Idx].bActive == true)
        {
            u8Warn |= (uint8_t)(1u << u8Idx);
        }
    }

    BmsCore_u8WarnMask = u8Warn;
}

/**
 * @brief Return min/max mV across all enabled cell channels; false if any enabled cell is missing/invalid.
 */
static bool BmsCore_ReadCellBounds(const BmsAfe_Reading *pstReading, bool bOpenWire,
                                   int16_t *ps16MinMv, int16_t *ps16MaxMv)
{
    int16_t s16Min = INT16_MAX;
    int16_t s16Max = INT16_MIN;
    uint8_t u8Ch;

    if ((bOpenWire == true) || (pstReading->cellMap == 0u))
    {
        return false;
    }

    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        if ((pstReading->cellMap & (uint16_t)(1u << u8Ch)) != 0u)
        {
            int16_t s16Mv = pstReading->channelMv[u8Ch];

            if (s16Mv <= 0)
            {
                return false;
            }
            if (s16Mv < s16Min)
            {
                s16Min = s16Mv;
            }
            if (s16Mv > s16Max)
            {
                s16Max = s16Mv;
            }
        }
    }

    *ps16MinMv = s16Min;
    *ps16MaxMv = s16Max;
    return true;
}

/**
 * @brief Track exact 1 mV software recovery while an AFE COV/CUV bit stays held by coarse hardware hysteresis.
 */
static void BmsCore_StepVoltRecover(BmsCore_HwRecover_t *pstState, bool bAfeFault, bool bCellsValid,
                                    bool bAtClear, bool bAtTrip, uint32_t u32Tick)
{
    if ((bAfeFault == false) || (bCellsValid == false) || (bAtTrip == true))
    {
        pstState->bTiming    = false;
        pstState->bRecovered = false;
        return;
    }

    if (bAtClear == false)
    {
        pstState->bTiming = false; /* inside user hysteresis band: hold current state */
        return;
    }

    if (pstState->bRecovered == false)
    {
        if (pstState->bTiming == false)
        {
            pstState->bTiming      = true;
            pstState->u32SinceTick = u32Tick;
        }
        if ((u32Tick - pstState->u32SinceTick) >= BmsCore_u32ProtRecoveryTicks)
        {
            pstState->bRecovered = true;
        }
    }
}

static int32_t BmsCore_ChargeMa(const BmsAfe_Reading *pstSample);

/**
 * @brief Current sensor check on a new CC3 reading (buildMode 2): shunt or sense wires open, shorted or loose.
 *
 *  - The reading stays at the end of the AFE's range, which no pack current reaches.
 *  - No current is read, yet the average cell moves by 150 mV within 30 min: a charge or a load the
 *    sensor does not see. After a current stops cells drift by themselves, so the comparison starts
 *    60 s later, and a rise counts only after 10 min of rest (they recover after a discharge).
 * It ends once the sensor reads real currents again, or the cells rest for a whole window.
 * It is reported and logged. It does not stop the charge: the voltage limits do not need the sensor.
 */
static BMS_CORE_NOINLINE void BmsCore_StepSensor(const BmsAfe_Reading *pstReading, int32_t s32Ma, uint32_t u32Tick)
{
    int32_t  s32AbsMa = (s32Ma < 0) ? -s32Ma : s32Ma;
    int32_t  s32SumMv = 0;
    int32_t  s32MeanMv;
    int32_t  s32MoveMv;
    uint32_t u32Zero;
    uint8_t  u8Cells = 0u;
    uint8_t  u8Ch;

    if (s32AbsMa >= BMS_CORE_SENSOR_MAX_MA)
    {
        BmsCore_bSensorZero  = false;
        BmsCore_u8SensorReal = 0u;
        if (BmsCore_u8SensorHigh < BMS_CORE_SENSOR_COUNT)
        {
            BmsCore_u8SensorHigh++;
        }
        BmsCore_bSensorFault = BmsCore_bSensorFault || (BmsCore_u8SensorHigh >= BMS_CORE_SENSOR_COUNT);
        return;
    }
    BmsCore_u8SensorHigh = 0u;

    if (s32AbsMa >= BMS_CORE_SENSOR_ZERO_MA)
    {
        BmsCore_bSensorZero  = false;
        BmsCore_u8SensorReal = (s32AbsMa < BMS_CORE_SENSOR_REAL_MA)             ? 0u
                               : (BmsCore_u8SensorReal < BMS_CORE_SENSOR_COUNT) ? (uint8_t)(BmsCore_u8SensorReal + 1u)
                                                                                : BMS_CORE_SENSOR_COUNT;
        if (BmsCore_u8SensorReal >= BMS_CORE_SENSOR_COUNT)
        {
            BmsCore_bSensorFault = false;
        }
        return;
    }
    BmsCore_u8SensorReal = 0u;

    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        if ((pstReading->cellMap & (1u << u8Ch)) != 0u)
        {
            if (pstReading->channelMv[u8Ch] <= 0)
            {
                BmsCore_bSensorZero = false; /* an open cell: no comparison */
                return;
            }
            s32SumMv += pstReading->channelMv[u8Ch];
            u8Cells++;
        }
    }
    if (u8Cells == 0u)
    {
        return;
    }
    s32MeanMv = s32SumMv / (int32_t)u8Cells;

    if (BmsCore_bSensorZero == false)
    {
        BmsCore_bSensorZero       = true;
        BmsCore_bSensorBase       = false;
        BmsCore_u32SensorZeroTick = u32Tick;
        return;
    }
    u32Zero = u32Tick - BmsCore_u32SensorZeroTick;
    if (u32Zero < BMS_CORE_SENSOR_SETTLE_TK)
    {
        return;
    }
    if (BmsCore_bSensorBase == false)
    {
        BmsCore_bSensorBase       = true;
        BmsCore_s32SensorBaseMv   = s32MeanMv;
        BmsCore_u32SensorBaseTick = u32Tick;
        return;
    }

    s32MoveMv = s32MeanMv - BmsCore_s32SensorBaseMv;
    if ((s32MoveMv <= -BMS_CORE_SENSOR_MOVE_MV) ||
        ((s32MoveMv >= BMS_CORE_SENSOR_MOVE_MV) &&
         ((BmsCore_u32SensorBaseTick - BmsCore_u32SensorZeroTick) >= BMS_CORE_SENSOR_REST_TK)))
    {
        BmsCore_bSensorFault      = true;
        BmsCore_s32SensorBaseMv   = s32MeanMv; /* go on from here: a rest ends the fault */
        BmsCore_u32SensorBaseTick = u32Tick;
    }
    else if ((u32Tick - BmsCore_u32SensorBaseTick) >= BMS_CORE_SENSOR_WINDOW_TK)
    {
        if ((s32MoveMv <= BMS_CORE_SENSOR_STILL_MV) && (s32MoveMv >= -BMS_CORE_SENSOR_STILL_MV))
        {
            BmsCore_bSensorFault = false;
        }
        BmsCore_s32SensorBaseMv   = s32MeanMv;
        BmsCore_u32SensorBaseTick = u32Tick;
    }
    else if (((BmsCore_u32SensorBaseTick - BmsCore_u32SensorZeroTick) < BMS_CORE_SENSOR_REST_TK) &&
             (u32Zero >= BMS_CORE_SENSOR_REST_TK))
    {
        BmsCore_s32SensorBaseMv   = s32MeanMv; /* rested: from now on a rise counts too */
        BmsCore_u32SensorBaseTick = u32Tick;
    }
    else
    {
        /* within the window */
    }
}

/**
 * @brief Charge and discharge overcurrent from CC3, with buildMode 2 only.
 *
 * The AFE trips on its own within its delay, but only in 2 mV steps rounded up (18 A at
 * 110 uOhm, never under 4 mV): that is the fast backstop, this the exact limit. Either one
 * raises the fault. Charge overcurrent cuts DIO23 and holds it for 30 s, since the current is
 * gone the moment it is cut. Discharge overcurrent is reported; this board has no switch for it.
 */
static BMS_CORE_NOINLINE void BmsCore_StepCurrent(const BmsAfe_Reading *pstReading, uint32_t u32Tick)
{
    int32_t  s32Ma    = BmsCore_ChargeMa(pstReading);
    bool     bAfeOcc  = (pstReading->activeAfeFaults & BMS_FAULT_OCC) != 0u;
    bool     bAfeOcd  = (pstReading->activeAfeFaults & BMS_FAULT_OCD) != 0u;
    uint32_t u32Next;
    uint32_t u32Hold;

    if (pstReading->currentMode == false)
    {
        BmsCore_stOcc = (BmsCore_PackDebounce_t){0};
        BmsCore_stOcd = (BmsCore_PackDebounce_t){0};
        BmsCore_bSensorFault = false;
        BmsCore_bSensorZero  = false;
    }
    else
    {
        if (bAfeOcc == true) /* the AFE has waited its own delay; the hold starts when it ends */
        {
            BmsCore_stOcc.bActive   = true;
            BmsCore_stOcc.u8Pending = 1u;
        }
        if (bAfeOcd == true)
        {
            BmsCore_stOcd.bActive   = true;
            BmsCore_stOcd.u8Pending = 1u;
        }

        if (pstReading->currentsCycle != BmsCore_u32CurrentCycle)
        {
            BmsCore_u32CurrentCycle = pstReading->currentsCycle;
            u32Hold = (BmsCore_u32ProtRecoveryTicks > BMS_CORE_OCC_HOLD_TICKS) ? BmsCore_u32ProtRecoveryTicks
                                                                               : BMS_CORE_OCC_HOLD_TICKS;
            /* Active ends 10 % under the limit. */
            BmsCore_StepPackDebounce(&BmsCore_stOcc,
                                     bAfeOcc || (s32Ma >= (BmsCore_stOcc.bActive ? ((BmsCore_s32OccTripMa / 10) * 9)
                                                                                 : BmsCore_s32OccTripMa)),
                                     BmsCore_stOcc.bActive ? u32Hold : BMS_CORE_OC_DELAY_TICKS, u32Tick);
            BmsCore_StepPackDebounce(&BmsCore_stOcd,
                                     bAfeOcd || (-s32Ma >= (BmsCore_stOcd.bActive ? ((BmsCore_s32OcdTripMa / 10) * 9)
                                                                                  : BmsCore_s32OcdTripMa)),
                                     BmsCore_stOcd.bActive ? BmsCore_u32ProtRecoveryTicks : BMS_CORE_OC_DELAY_TICKS,
                                     u32Tick);
            BmsCore_StepSensor(pstReading, s32Ma, u32Tick);
        }
    }

    u32Next = (BmsCore_stOcc.bActive ? BMS_FAULT_OCC : 0u) | (BmsCore_stOcd.bActive ? BMS_FAULT_OCD : 0u) |
              (BmsCore_bSensorFault ? BMS_FAULT_SENSOR : 0u);
    /* What the AFE raised, it logs itself. */
    BmsCore_u32PackFaultEdges      |= u32Next & ~(BmsCore_u32CurrentActiveMask | pstReading->activeAfeFaults);
    BmsCore_u32PackFaultClearEdges |= BmsCore_u32CurrentActiveMask & ~u32Next;
    BmsCore_u32PackLatchedMask     |= u32Next;
    BmsCore_u32CurrentActiveMask    = u32Next;
}

/**
 * @brief The lowest cell stays at or under the shutdown voltage: ask the BLE task to switch the board off.
 *
 * Only at rest: a load pulls the cells down for a moment, and a charger is what the pack needs.
 * Never with an open wire, which reads as an empty cell, and not in the first 5 min after a start,
 * so that an empty pack can be connected and charged. That is why the AFE's own cell voltage
 * shutdown is not used: it would switch off on an open wire (TRM 7.5).
 */
static BMS_CORE_NOINLINE void BmsCore_StepShutdown(const BmsAfe_Reading *pstReading, bool bCellsValid,
                                                   int16_t s16MinMv, uint32_t u32Tick)
{
    bool bWas  = BmsCore_stShutdown.bActive;
    bool bRest = (pstReading->model.batteryState != BMS_CORE_CHART_CHARGE) &&
                 (pstReading->model.batteryState != BMS_CORE_CHART_DISCHARGE);
    bool bLow  = (BmsCore_u16ShutdownMv != 0u) && (bCellsValid == true) && (bRest == true) &&
                 (s16MinMv <= (int16_t)BmsCore_u16ShutdownMv) &&
                 ((u32Tick >= BMS_CORE_SHUTDOWN_BOOT_TK) || (BmsCore_u8TickWraps != 0u));

    BmsCore_StepPackDebounce(&BmsCore_stShutdown, bLow, BMS_CORE_SHUTDOWN_HOLD_TK, u32Tick);
    if (BmsCore_stShutdown.bActive != bWas)
    {
        BmsCore_u8ShutdownTries = ((bWas == false) && (BMS_BOARD_AFE_SHUTDOWN != 0)) ? BMS_CORE_SHUTDOWN_TRIES : 0u;
    }
}

/* DIO23 follows the faults of BMS_FAULT_MASK_CHARGE_CUT. Never clear a latched OV here. */
static void BmsCore_CheckCharge(const BmsAfe_Reading *pstReading, uint32_t u32Tick)
{
    bool    bOpenWire    = ((pstReading->activeAfeFaults & BMS_FAULT_OPEN_WIRE) != 0u) ||
                           ((pstReading->safety[1] & 0x0Cu) == 0x0Cu);
    bool    bAfeCovLatch = (bOpenWire == false) && ((pstReading->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) != 0u);
    bool    bAfeCov      = (bOpenWire == false) &&
                           (((pstReading->safety[1] & BMS_CORE_AFE_SSA_COV_BIT) != 0u) ||
                            (((pstReading->activeAfeFaults & BMS_CORE_AFE_FAULT_BLOCK_MASK) != 0u) &&
                             (bAfeCovLatch == false)));
    bool    bAfeCuv      = (bOpenWire == false) &&
                           (((pstReading->safety[1] & BMS_CORE_AFE_SSA_CUV_BIT) != 0u) ||
                            ((pstReading->activeAfeFaults & (1u << 1)) != 0u));
    int16_t s16MinMv     = 0;
    int16_t s16MaxMv     = 0;
    bool    bCellsValid  = BmsCore_ReadCellBounds(pstReading, bOpenWire, &s16MinMv, &s16MaxMv);
    /* A substituted pair mean cannot prove that each physical cell has recovered. */
    bool    bCanRecover  = bCellsValid && (pstReading->skewMask == 0u) && (s16MaxMv <= 5500);
    uint8_t u8Cut        = 0u; /* BMS_CORE_CUT_*: the charge faults active now */
    uint8_t u8Start;

    BmsCore_StepVoltRecover(&BmsCore_stCovRecov, bAfeCov, bCanRecover,
                            (s16MaxMv <= (int16_t)BmsCore_u16CovClearMv),
                            (s16MaxMv >= (int16_t)BmsCore_u16CovTripMv), u32Tick);
    BmsCore_StepVoltRecover(&BmsCore_stCuvRecov, bAfeCuv, bCanRecover,
                            (s16MinMv >= (int16_t)BmsCore_u16CuvClearMv),
                            (s16MinMv <= (int16_t)BmsCore_u16CuvTripMv), u32Tick);

    /* Exact 1 mV software COV/CUV fallback covers BQ76952 50.6 mV rounding & 4048 mV CUV clamp. */
    if (bCellsValid == true)
    {
        bool     bWantCovSw = BmsCore_stCovSw.bActive ? (!bCanRecover || (s16MaxMv > (int16_t)BmsCore_u16CovClearMv))
                                                      : (s16MaxMv >= (int16_t)BmsCore_u16CovTripMv);
        bool     bWantCuvSw = BmsCore_stCuvSw.bActive ? (!bCanRecover || (s16MinMv < (int16_t)BmsCore_u16CuvClearMv))
                                                      : (s16MinMv <= (int16_t)BmsCore_u16CuvTripMv);
        uint32_t u32NextSw;
        uint32_t u32RisenSw;
        uint32_t u32ClearedSw;

        BmsCore_StepPackDebounce(&BmsCore_stCovSw, bWantCovSw,
                                 BmsCore_stCovSw.bActive ? BmsCore_u32ProtRecoveryTicks : BmsCore_u32CovDelayTicks,
                                 u32Tick);
        BmsCore_StepPackDebounce(&BmsCore_stCuvSw, bWantCuvSw,
                                 BmsCore_stCuvSw.bActive ? BmsCore_u32ProtRecoveryTicks : BmsCore_u32CuvDelayTicks,
                                 u32Tick);
        u32NextSw    = (BmsCore_stCovSw.bActive ? (1u << 0) : 0u) |
                       (BmsCore_stCuvSw.bActive ? (1u << 1) : 0u);
        u32RisenSw   = u32NextSw & ~BmsCore_u32SwVoltActiveMask;
        u32ClearedSw = BmsCore_u32SwVoltActiveMask & ~u32NextSw;
        BmsCore_u32SwVoltActiveMask = u32NextSw;
        BmsCore_u32PackLatchedMask |= u32NextSw;
        if (u32RisenSw != 0u)
        {
            BmsCore_u32PackFaultEdges |= u32RisenSw;
        }
        if (u32ClearedSw != 0u)
        {
            BmsCore_u32PackFaultClearEdges |= u32ClearedSw;
        }
    }
    else
    {
        BmsCore_CancelPending(&BmsCore_stCovSw);
        BmsCore_CancelPending(&BmsCore_stCuvSw);
    }
    if (((pstReading->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) != 0u) || (BmsCore_stCovSw.bActive == true))
    {
        u8Cut |= BMS_CORE_CUT_CELL_OV;
    }
    BmsCore_StepCurrent(pstReading, u32Tick);
    if (((pstReading->safety[1] & BMS_CORE_AFE_SSA_OCC_BIT) != 0u) || (BmsCore_stOcc.bActive == true))
    {
        u8Cut |= BMS_CORE_CUT_OCC;
    }
    if (bOpenWire == false)
    {
        if ((bAfeCov == true) && (BmsCore_stCovRecov.bRecovered == false))
        {
            u8Cut |= BMS_CORE_CUT_CELL_OV;
        }
    }
    else
    {
        u8Cut |= BMS_CORE_CUT_OPEN_WIRE;
    }
    BmsCore_StepNtc(pstReading, u32Tick);
    u8Cut |= (BmsCore_u8NtcOver != 0u) ? BMS_CORE_CUT_OVER_T : 0u;
    u8Cut |= (BmsCore_u8NtcUnder != 0u) ? BMS_CORE_CUT_UNDER_T : 0u;
    BmsCore_StepPackVolt(pstReading, u32Tick);
    u8Cut |= (BmsCore_stPackOv.bActive == true) ? BMS_CORE_CUT_PACK_OV : 0u;
    BmsCore_StepWarnings(pstReading, u32Tick, !bCellsValid);

    /* What may start a cut now: nothing in Discharge, an open wire only in Charge. A cut then holds
     * until its fault clears, whatever the state: the cut itself ends the charge, and without the
     * hold DIO23 would go on and off for as long as the charger is there. */
    u8Start = (pstReading->model.batteryState == BMS_CORE_CHART_DISCHARGE) ? 0u
              : (pstReading->model.batteryState == BMS_CORE_CHART_CHARGE)  ? u8Cut
                                                                          : (uint8_t)(u8Cut & (uint8_t)~BMS_CORE_CUT_OPEN_WIRE);
    BmsCore_u8CutAfe = (uint8_t)((BmsCore_u8CutAfe & u8Cut) | u8Start);
    BmsCore_ApplyCharge();
    BmsCore_StepShutdown(pstReading, bCellsValid, s16MinMv, u32Tick);
}

/**
 * @brief A BMS fault keeps the board awake, and wakes it from Sleep: the buzzer sounds only awake.
 *
 * An undervoltage does so only if a shutdown voltage is set, and until it is reached: without one
 * an empty pack would be drained further, so it may sleep as before.
 *
 * @param[in] u32Tick  Current 10 ms tick.
 */
static void BmsCore_UpdateAwakeHold(uint32_t u32Tick)
{
    BmsAfe_Reading *pstNow = &BmsCore_stSnapshot;
    uint32_t        u32Bms;
    uint32_t        u32Afe = pstNow->activeAfeFaults;

    if ((BmsCore_stCovRecov.bRecovered == true) && ((pstNow->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) == 0u))
    {
        u32Afe &= ~BMS_FAULT_CELL_OV; /* as BmsCore_Compose */
    }
    if (BmsCore_stCuvRecov.bRecovered == true)
    {
        u32Afe &= ~BMS_FAULT_CELL_UV;
    }
    u32Bms = (u32Afe | BmsCore_u32PackActiveMask | BmsCore_u32NtcActiveMask | BmsCore_u32SwVoltActiveMask |
              BmsCore_u32CurrentActiveMask) & BMS_FAULT_MASK_BMS;

    BmsCore_bActiveFault = (u32Bms != 0u);
    BmsCore_bAwakeHold   = ((u32Bms & ~BMS_FAULT_MASK_UV) != 0u) ||
                           ((u32Bms != 0u) && (BmsCore_u16ShutdownMv != 0u));
    if (BmsCore_stShutdown.bActive == true)
    {
        BmsCore_bAwakeHold = (BmsCore_u8ShutdownTries != 0u); /* only until the board is off, or gave up */
    }

    BmsChart_SetAwake(BmsCore_bAwakeHold);
    if ((BmsCore_bAwakeHold == true) && (BmsChart_InSleep() == true) && (BmsCore_bStorage == false))
    {
        BmsCore_bWakePending = true; /* next chart step sees button_time 1: Sleep -> Standby */
        BmsCore_u32WakeTick  = u32Tick;
    }
}

/*============================================================================*/
/*                              SWI EXECUTION                                 */
/*============================================================================*/

/**
 * @brief Pack current from the last CC3 read in mA (+ charging), 0 if none was read yet.
 */
static int32_t BmsCore_ChargeMa(const BmsAfe_Reading *pstSample)
{
    static const int32_t as32TenthMa[4] = {1, 10, 100, 1000}; /* currentUnit 1..4: 0.1, 1, 10, 100 mA */

    if ((pstSample->currentsCycle == 0u) || (pstSample->currentUnit < 1u) || (pstSample->currentUnit > 4u))
    {
        return 0;
    }

    return ((int32_t)pstSample->cc3Current * as32TenthMa[pstSample->currentUnit - 1u]) / 10;
}

/**
 * @brief Undo charger balance-lead skew in one cell burst, in place.
 *
 * A hobby charger's balance lead (SkyRC) shares the sense wires with the AFE. Its balance
 * current drops a voltage on a shared wire, which reads on one cell as +E and on the cell
 * next to it as -E: logs bms-20261205-* show adjacent cells at +200 / -400 / +200 mV with
 * their sum unchanged (spread 600..900 mV on a pack within 20 mV), always while charging.
 * Only in Charge (state, or CC3 >= 50 mA): for every run of adjacent populated cells that are
 * each >= 25 mV from the pack median, holding two adjacent cells >= 150 mV from it in
 * opposite directions, whose deviations largely cancel (|sum| <= half of the sum of
 * |deviation|), each cell is set to the run's mean: the run's true total is kept, the wire
 * drop is removed. A real high or low cell is one-signed and never touched, and a pack at
 * rest or discharging is never touched at all, however unbalanced.
 * Limit: a skewed edge cell (cell 1 or the top cell) has no neighbour to cancel against and
 * is left as read. Replays of those logs: 93 % of the wild scans corrected, no clean scan
 * changed. The AFE's own protections (COV/CUV) still see the raw cells.
 *
 * @param[in,out] ps16Mv  The 16 channel voltages, mV.
 * @param[in]     u16Map  Populated channels; adjacency follows this order (VC11..14 skipped on 12S, VC13/14 on 14S).
 *
 * @return The channels replaced (0 = none).
 */
static uint16_t BmsCore_CorrectSkew(int16_t *ps16Mv, uint16_t u16Map)
{
    int16_t  as16Sorted[BMS_AFE_CHANNELS];
    uint8_t  au8Ch[BMS_AFE_CHANNELS];
    uint8_t  u8N = 0u;
    uint8_t  u8I;
    uint8_t  u8J;
    int32_t  s32Median;
    uint16_t u16Mask = 0u;

    for (u8I = 0u; u8I < BMS_AFE_CHANNELS; u8I++)
    {
        if ((u16Map & (uint16_t)(1u << u8I)) != 0u)
        {
            int16_t s16V = ps16Mv[u8I];

            au8Ch[u8N] = u8I;
            for (u8J = u8N; (u8J > 0u) && (as16Sorted[u8J - 1u] > s16V); u8J--)
            {
                as16Sorted[u8J] = as16Sorted[u8J - 1u]; /* insertion sort for the median */
            }
            as16Sorted[u8J] = s16V;
            u8N++;
        }
    }

    if (u8N < 3u)
    {
        return 0u;
    }

    s32Median = ((int32_t)as16Sorted[(u8N - 1u) / 2u] + (int32_t)as16Sorted[u8N / 2u]) / 2;

    u8I = 0u;
    while (u8I < u8N)
    {
        int32_t s32Sum    = 0;
        int32_t s32AbsSum = 0;
        int32_t s32Prev   = 0;
        bool    bPair     = false;

        for (u8J = u8I; u8J < u8N; u8J++)
        {
            int32_t s32Dev = (int32_t)ps16Mv[au8Ch[u8J]] - s32Median;
            int32_t s32Abs = (s32Dev < 0) ? -s32Dev : s32Dev;

            if (s32Abs < BMS_CORE_SKEW_MEMBER_MV)
            {
                break; /* the run ends at a cell near the median */
            }

            /* +E next to -E (or -E next to +E), both strong: a wire drop between them */
            bPair = bPair || ((u8J > u8I) &&
                              (((s32Prev >= BMS_CORE_SKEW_STRONG_MV) && (s32Dev <= -BMS_CORE_SKEW_STRONG_MV)) ||
                               ((s32Prev <= -BMS_CORE_SKEW_STRONG_MV) && (s32Dev >= BMS_CORE_SKEW_STRONG_MV))));
            s32Prev    = s32Dev;
            s32Sum    += s32Dev;
            s32AbsSum += s32Abs;
        }

        if (u8J == u8I)
        {
            u8I++; /* this cell is near the median: no run here */
            continue;
        }

        if ((bPair == true) && ((2 * ((s32Sum < 0) ? -s32Sum : s32Sum)) <= s32AbsSum))
        {
            int32_t s32Len  = (int32_t)(u8J - u8I);
            int32_t s32Mean = s32Median + ((s32Sum + ((s32Sum < 0) ? -(s32Len / 2) : (s32Len / 2))) / s32Len);
            uint8_t u8K;

            for (u8K = u8I; u8K < u8J; u8K++)
            {
                ps16Mv[au8Ch[u8K]] = (int16_t)s32Mean;
                u16Mask |= (uint16_t)(1u << au8Ch[u8K]);
            }
        }

        u8I = u8J;
    }

    return u16Mask;
}

/**
 * @brief Apply calibrated logical per-cell trims (mV) at cell-burst completion.
 *
 * Maps logical cells 0..11 across populated cellMap bits (skipping unpopulated VC11..14
 * BMS_BOARD_CELL_MAP) before skew correction and models run.
 */
static void BmsCore_ApplyCellOffsets(BmsAfe_Reading *pstSample)
{
    int16_t   as16CellOff[BMS_AFE_CHANNELS];
    uintptr_t uKey;
    uint8_t   u8Ch;
    uint8_t   u8Cell = 0u;

    if ((pstSample == NULL) || (pstSample->cellMap == 0u))
    {
        return;
    }

    uKey = HwiP_disable();
    (void)memcpy(as16CellOff, BmsCore_as16CellOffsetMv, sizeof(as16CellOff));
    HwiP_restore(uKey);

    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        if ((pstSample->cellMap & (uint16_t)(1u << u8Ch)) == 0u)
        {
            continue;
        }

        if ((u8Cell < BMS_AFE_CHANNELS) && (as16CellOff[u8Cell] != 0) && (pstSample->channelMv[u8Ch] > 0))
        {
            int32_t s32Adj = (int32_t)pstSample->channelMv[u8Ch] + (int32_t)as16CellOff[u8Cell];
            if (s32Adj < 0)
            {
                s32Adj = 0;
            }
            else if (s32Adj > INT16_MAX)
            {
                s32Adj = INT16_MAX;
            }
            pstSample->channelMv[u8Ch] = (int16_t)s32Adj;
        }

        u8Cell++;
    }
}

/**
 * @brief Apply runtime NTC enable mask and per-sensor degC trims to measured AFE thermistors.
 */
static void BmsCore_ApplyNtcConfig(BmsAfe_Reading *pstSample)
{
    int8_t    as8OffsetC[BMS_AFE_NTC_COUNT];
    uint8_t   u8Mask;
    uintptr_t uKey;
    uint8_t   u8Ch;

    if ((pstSample == NULL) || (pstSample->ntcMeasured == false))
    {
        return;
    }

    uKey = HwiP_disable();
    (void)memcpy(as8OffsetC, BmsCore_as8NtcOffsetC, sizeof(as8OffsetC));
    u8Mask = BmsCore_u8NtcEnabledMask;
    HwiP_restore(uKey);

    for (u8Ch = 0u; u8Ch < BMS_AFE_NTC_COUNT; u8Ch++)
    {
        int32_t s32Dc;

        if ((u8Mask & (uint8_t)(1u << u8Ch)) == 0u)
        {
            pstSample->ntcDc[u8Ch] = BMS_AFE_NTC_OPEN_DC;
            continue;
        }

        if ((pstSample->ntcDc[u8Ch] <= BMS_AFE_NTC_OPEN_DC) || (pstSample->ntcDc[u8Ch] >= BMS_AFE_NTC_SHORT_DC) ||
            (as8OffsetC[u8Ch] == 0))
        {
            continue;
        }

        s32Dc = (int32_t)pstSample->ntcDc[u8Ch] + ((int32_t)as8OffsetC[u8Ch] * 10);
        if (s32Dc <= BMS_AFE_NTC_OPEN_DC)
        {
            s32Dc = BMS_AFE_NTC_OPEN_DC + 1;
        }
        else if (s32Dc >= BMS_AFE_NTC_SHORT_DC)
        {
            s32Dc = BMS_AFE_NTC_SHORT_DC - 1;
        }
        pstSample->ntcDc[u8Ch] = (int16_t)s32Dc;
    }
}

/**
 * @brief Apply pack trim, cell stats recomputation, and NTC trims on completed cycles.
 *
 * Runs on BmsCore's private published copy (never mutating bq76952_sm's persistent afe_work
 * buffer across slow-read skips, so packMv and ntcDc never get overwritten or 10x-summed).
 */
static void BmsCore_ApplyPostCycleTrims(BmsAfe_Reading *pstSample)
{
    int16_t   as16CellOff[BMS_AFE_CHANNELS];
    int16_t   s16PackOff;
    uintptr_t uKey;
    uint8_t   u8Ch;
    uint8_t   u8Cell      = 0u;
    bool      bAnyCellOff = false;
    int32_t   s32Max      = INT16_MIN;
    int32_t   s32Min      = INT16_MAX;

    if (pstSample == NULL)
    {
        return;
    }

    if (pstSample->cellMap != 0u)
    {
        uKey = HwiP_disable();
        (void)memcpy(as16CellOff, BmsCore_as16CellOffsetMv, sizeof(as16CellOff));
        s16PackOff = BmsCore_s16PackOffsetMv;
        HwiP_restore(uKey);

        for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
        {
            if ((pstSample->cellMap & (uint16_t)(1u << u8Ch)) == 0u)
            {
                continue;
            }

            if ((u8Cell < BMS_AFE_CHANNELS) && (as16CellOff[u8Cell] != 0))
            {
                bAnyCellOff = true;
            }

            {
                int32_t s32Mv = (int32_t)pstSample->channelMv[u8Ch];
                s32Max = (s32Mv > s32Max) ? s32Mv : s32Max;
                s32Min = (s32Mv < s32Min) ? s32Mv : s32Min;
            }
            u8Cell++;
        }

        if ((bAnyCellOff == true) && (u8Cell > 0u))
        {
            pstSample->afeMaxCellMv = (int16_t)s32Max;
            pstSample->afeMinCellMv = (int16_t)s32Min;
        }

        if (pstSample->packMv >= BMS_CORE_PACK_MIN_MV)
        {
            pstSample->packMv = (uint32_t)((int32_t)pstSample->packMv + s16PackOff);
        }
    }

    BmsCore_ApplyNtcConfig(pstSample);
}

/**
 * @brief Complete a copy of the snapshot: the faults the core itself decides, and while no cycle
 *        completes the engine's state and error of now.
 */
static void BmsCore_Compose(BmsAfe_Reading *pstOut)
{
    uint32_t u32Active = BmsCore_u32PackActiveMask | BmsCore_u32NtcActiveMask | BmsCore_u32SwVoltActiveMask |
                         BmsCore_u32CurrentActiveMask;

    if (((pstOut->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) == 0u) && (BmsCore_stCovRecov.bRecovered == true) &&
        (BmsCore_stCovSw.bActive == false))
    {
        pstOut->activeAfeFaults &= ~BMS_FAULT_CELL_OV;
    }
    if ((BmsCore_stCuvRecov.bRecovered == true) && (BmsCore_stCuvSw.bActive == false))
    {
        pstOut->activeAfeFaults &= ~BMS_FAULT_CELL_UV;
    }
    pstOut->activeAfeFaults  |= u32Active | (BmsCore_bAfeLost ? BMS_FAULT_AFE_LOST : 0u);
    pstOut->latchedAfeFaults |= BmsCore_u32PackLatchedMask;
    if ((BmsCore_u32Tick - BmsCore_u32CycleTick) >= BMS_CORE_AFE_STALE_TICKS)
    {
        /* A completed cycle always stores RUN. This one is old, so report what the
         * engine does now; RUN here is only a retry between failures. */
        pstOut->state     = BmsAfe_EngineState();
        pstOut->lastError = BmsAfe_LastError();
        if (pstOut->state == (uint8_t)BMS_AFE_ST_RUN)
        {
            pstOut->state = (uint8_t)BMS_AFE_ST_BACKOFF;
        }
    }
}

/**
 * @brief Freeze the reading that showed a fault rise or clear, in the same SWI run, for the log.
 *
 * The log task may come much later, after other cycles: it must not take the reading of then.
 * If the ring is full the edges join the newest event, whose reading stays.
 */
static BMS_CORE_NOINLINE void BmsCore_FreezeFaults(void)
{
    uint32_t            u32Risen   = BmsAfe_TakeFaultEdges() | BmsCore_u32PackFaultEdges;
    uint32_t            u32Cleared = BmsAfe_TakeFaultClearEdges() | BmsCore_u32PackFaultClearEdges;
    BmsCore_FaultEvent *pstEv;
    uint32_t            u32Active;

    if ((u32Risen | u32Cleared) == 0u)
    {
        return;
    }
    BmsCore_u32PackFaultEdges      = 0u;
    BmsCore_u32PackFaultClearEdges = 0u;

    if (BmsCore_u8FaultEvCount < BMS_CORE_FAULT_EVENTS)
    {
        pstEv = &BmsCore_astFaultEv[(BmsCore_u8FaultEvHead + BmsCore_u8FaultEvCount) % BMS_CORE_FAULT_EVENTS];
        BmsCore_u8FaultEvCount++;
        pstEv->u32Risen   = 0u;
        pstEv->u32Cleared = 0u;
        pstEv->u32Tick    = BmsCore_u32Tick;
        pstEv->bHave      = BmsCore_bHaveReading;
        pstEv->stReading  = BmsCore_stSnapshot;
        BmsCore_Compose(&pstEv->stReading);
        u32Active = pstEv->stReading.activeAfeFaults;
    }
    else
    {
        pstEv     = &BmsCore_astFaultEv[(BmsCore_u8FaultEvHead + BmsCore_u8FaultEvCount - 1u) % BMS_CORE_FAULT_EVENTS];
        u32Active = BmsCore_stSnapshot.activeAfeFaults | BmsCore_u32SwVoltActiveMask | BmsCore_u32CurrentActiveMask |
                    BmsCore_u32NtcActiveMask;
    }
    pstEv->u32Risen |= u32Risen;
    /* Some have two sources, the AFE and the core: cleared only once both are. */
    pstEv->u32Cleared |= u32Cleared & ~(u32Active & (BMS_FAULT_CELL_OV | BMS_FAULT_CELL_UV | BMS_FAULT_OCC |
                                                    BMS_FAULT_OCD | BMS_FAULT_OVERTEMP | BMS_FAULT_UNDERTEMP));
}

/**
 * @brief Callback invoked by the AFE engine when the 32-byte cell burst completes.
 *
 * Charger balance-lead skew is corrected first, so the models, balancing, charge checks,
 * telemetry and advertising all see the same cells (skewMask marks what was replaced).
 *
 * @param[in,out] pstSample  Reading being populated for this cycle.
 * @param[in]     u32Tick    Current 10 ms tick.
 */
static void BmsCore_OnCellsReady(BmsAfe_Reading *pstSample, uint32_t u32Tick)
{
    uint32_t u32Period = BmsAfe_LowPower() ? BMS_CORE_LP_PERIOD_TICKS : BMS_CORE_PERIOD_TICKS;
    int32_t  s32CurrentMa = BmsCore_ChargeMa(pstSample);
    uint16_t u16ChartButtonS = BmsCore_bWakePending ? 1u : BmsCore_u16ButtonSeconds;

    BmsCore_ApplyCellOffsets(pstSample);
    pstSample->skewMask = ((s32CurrentMa >= BMS_CORE_SKEW_CHARGE_MA) ||
                           (BmsAfe_Latest()->model.batteryState == BMS_CORE_CHART_CHARGE))
                              ? BmsCore_CorrectSkew(pstSample->channelMv, pstSample->cellMap)
                              : 0u;

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
    if (BmsCore_bSw1ConfirmPending == true)
    {
        if ((BmsCore_bStorage == true) || (BmsCore_bConnected == false) ||
            (BmsAfe_Latest()->model.batteryState != BMS_CORE_CHART_STANDBY) ||
            ((u32Tick - BmsCore_u32Sw1ConfirmTick) >= BMS_CORE_SW1_CONFIRM_TIMEOUT_TK))
        {
            BmsCore_bSw1ConfirmPending = false;
        }
        else if (u16ChartButtonS < BMS_CORE_CONFIRM_HOLD_S)
        {
            u16ChartButtonS = BMS_CORE_CONFIRM_HOLD_S;
        }
    }
#endif

    BmsModels_Step(pstSample->channelMv, pstSample->cellMap, u32Tick, u32Period, s32CurrentMa, BmsCore_bConnected,
                   u16ChartButtonS, &pstSample->model);
#if (BMS_SW1_TEST_CMD_ENABLED == 1)
    if (pstSample->model.batteryState != BMS_CORE_CHART_STANDBY)
    {
        BmsCore_bSw1ConfirmPending = false;
    }
#endif
    BmsCore_EvalStorage(pstSample, u32Tick);
    BmsCore_bWakePending = (BmsCore_bWakePending == true) && (BmsChart_InSleep() == true);
}

/**
 * @brief Priority-0 SWI handler: advances ticks, debounces SW1, steps AFE, and updates DIO23.
 *
 * @param[in] uArg0  Unused SwiP argument.
 * @param[in] uArg1  Unused SwiP argument.
 */
static void BmsCore_SwiHandler(uintptr_t uArg0, uintptr_t uArg1)
{
    bool bFastWake;
    bool bLowPowerWanted;

    (void)uArg0;
    (void)uArg1;

    /* Advance 10 ms tick from RTC and evaluate SW1 debounce/wake state machine. */
    BmsCore_AdvanceTick();
    BmsCore_StepButtonSm(BmsCore_u32Tick);
    bFastWake = (BmsCore_bWakePending == true) && ((BmsCore_u32Tick - BmsCore_u32WakeTick) < BMS_CORE_WAKE_FAST_TICKS);

    /* Open seqlock odd guard before publishing any new AFE measurement snapshot. */
    BmsCore_u32Seq++;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);

    /* Advance non-blocking BQ76952 state machine; when a full cycle finishes, update charge & balance. */
    if (BmsAfe_Step(BmsCore_u32Tick, BmsCore_OnCellsReady) == true)
    {
        BmsCore_stSnapshot = *BmsAfe_Latest();
        BmsCore_ApplyPostCycleTrims(&BmsCore_stSnapshot);
        BmsCore_bHaveReading = true;
        BmsCore_u32CycleTick = BmsCore_u32Tick;
        BmsCore_bAfeLost     = false;
        BmsCore_CheckCharge(&BmsCore_stSnapshot, BmsCore_u32Tick);
        if ((BmsCore_bStorage == true) && (BmsCore_HasDisqualifyingFault(&BmsCore_stSnapshot) == true))
        {
            BmsCore_LeaveStorage(true, BmsCore_u32Tick);
            BmsCore_stSnapshot.storageActive = false;
            BmsCore_bWakePending = (BmsCore_bWakePending == true) && (BmsChart_InSleep() == true);
        }
        BmsCore_UpdateAwakeHold(BmsCore_u32Tick);
        BmsCore_UpdateBalanceSm(&BmsCore_stSnapshot, BmsCore_u32Tick);

        /* Enter 2 s low-power polling only in chart Sleep with BLE disconnected, no recent wake,
         * and no Storage drain running (cells are balanced only while awake). */
        bLowPowerWanted = (BmsChart_InSleep() == true) && (BmsCore_bConnected == false) && (bFastWake == false) &&
                          (BmsCore_bStorageBleed == false) && (BmsCore_bAwakeHold == false);
        if (bLowPowerWanted != BmsCore_bLowPowerWanted)
        {
            BmsCore_bLowPowerWanted = bLowPowerWanted;
            BmsAfe_SetLowPower(bLowPowerWanted);
        }
    }

    /* Immediately exit 5 s low power if BLE connected or SW1 triggered a wake burst. */
    if (((BmsCore_bConnected == true) || (bFastWake == true)) && (BmsCore_bLowPowerWanted == true))
    {
        BmsCore_bLowPowerWanted = false;
        BmsAfe_SetLowPower(false);
    }

    /* A lost AFE is a peripheral fault: shown, not logged, and DIO23 stays as it was. */
    if ((BmsCore_u32Tick - BmsCore_u32CycleTick) >= BMS_CORE_AFE_LOST_TICKS)
    {
        BmsCore_bAfeLost = true;
        BmsCore_u32PackLatchedMask |= BMS_FAULT_AFE_LOST;
    }

    /* Failsafe: turn off active balancer if AFE readings stop arriving for > 3 cycles. */
    if ((BmsCore_bActiveEnabled == true) &&
        ((BmsCore_u32Tick - BmsCore_u32BalCheckedTick) > (3u * BMS_CORE_PERIOD_TICKS)))
    {
        BmsCore_StopBalance();
    }

    BmsCore_FreezeFaults();

    /* Reprogram ClockP for next 10 ms tick or deep one-shot standby wait. */
    BmsCore_PlanClock();

    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    BmsCore_u32Seq++;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Initialize GPIOs, open the AFE driver, and start the 10 ms RTC-backed ClockP tick.
 */
bool BmsCore_Start(const BmsThresholds *pstThresholds)
{
    SwiP_Params   stSwiParams;
    ClockP_Params stClockParams;
    uint32_t      u32TickUs;
    uint32_t      u32Period;

    /* Guard against repeated initialization after startup. */
    if (BmsCore_bRunning == true)
    {
        return true;
    }

    /* The stored charge temperature and pack-voltage windows apply from the first reading. */
    if (pstThresholds != NULL)
    {
        BmsCore_SetTempLimits(pstThresholds);
        BmsCore_SetPackLimits(pstThresholds);
    }

    /* Derive integer ClockP ticks per 10 ms core tick from DPL timer resolution. */
    u32TickUs = ClockP_getSystemTickPeriod();
    if ((u32TickUs == 0u) || ((BMS_CORE_TICK_US % u32TickUs) != 0u))
    {
        BmsCore_ApplyCharge();
        return false;
    }

    u32Period = BMS_CORE_TICK_US / u32TickUs;
    BmsCore_u32ClockPeriod = u32Period;
    BmsCore_u64StartTicks  = ClockP_getSystemTicks64();

    /* Construct priority-0 BMS SWI where AFE, DIO23 protection, models, and balancing execute. */
    SwiP_Params_init(&stSwiParams);
    stSwiParams.priority = BMS_CORE_SWI_PRIORITY;

    if (SwiP_construct(&BmsCore_stSwi, BmsCore_SwiHandler, &stSwiParams) == NULL)
    {
        BmsCore_ApplyCharge();
        return false;
    }

    /* Construct RTC-backed ClockP timer (initially stopped until GPIOs/AFE open). */
    ClockP_Params_init(&stClockParams);
    stClockParams.period    = u32Period;
    stClockParams.startFlag = false;

    if (ClockP_construct(&BmsCore_stClock, BmsCore_ClockIsr, u32Period, &stClockParams) == NULL)
    {
        SwiP_destruct(&BmsCore_stSwi);
        BmsCore_ApplyCharge();
        return false;
    }

    /* Configure active balancer pin (if fitted) and preserve SysConfig ALERT settings for parking. */
#if BMS_ACTIVE_BALANCER_FITTED
    GPIO_setConfig(CONFIG_GPIO_CELL_EN, GPIO_CFG_OUTPUT | GPIO_CFG_OUT_LOW);
#endif
    GPIO_getConfig(CONFIG_GPIO_ALERT_IN, &BmsCore_u32AlertConfig);
    GPIO_setCallback(CONFIG_GPIO_ALERT_IN, BmsCore_AlertEdgeIsr);
    GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
    GPIO_enableInt(CONFIG_GPIO_ALERT_IN);

    /* Enable falling-edge SW1 interrupt to wake MCU from standby immediately on button press. */
    GPIO_setCallback(CONFIG_GPIO_PUSH_IN, BmsCore_ButtonEdgeIsr);
    GPIO_clearInt(CONFIG_GPIO_PUSH_IN);
    GPIO_enableInt(CONFIG_GPIO_PUSH_IN);

    /* Register SWI wake callback, sync NTC mask, open BQ76952 engine with thresholds, and start 10 ms tick. */
    BmsAfe_SetNtcMask(BmsCore_u8NtcEnabledMask);
    BmsAfe_SetWakeFn(BmsCore_WakeSwi);
    (void)BmsAfe_Open(CONFIG_I2C_BMS, pstThresholds);

    BmsCore_u32CycleTick = BmsCore_u32Tick; /* the first cycle has the same time limit */
    ClockP_start(ClockP_handle(&BmsCore_stClock));
    BmsCore_bRunning = true;
    BmsCore_ApplyCharge();
    return true;
}

/**
 * @brief Configure Standby passive levelling spread thresholds in millivolts.
 */
void BmsCore_SetLevelling(uint16_t u16StartMv, uint16_t u16StopMv)
{
    /* Stop any levelling atomically before replacing its limits; it restarts on the new ones. */
    uintptr_t uKey = HwiP_disable();

    BmsCore_StopBalance();
    BmsCore_u16LevelStartMv = u16StartMv;
    BmsCore_u16LevelStopMv  = u16StopMv;
    HwiP_restore(uKey);
}

/**
 * @brief Configure staged active/passive balancing delta thresholds in millivolts.
 */
void BmsCore_SetBalanceThresholds(uint8_t u8ActiveStartMv, uint8_t u8ActiveStopMv, uint8_t u8PassiveStopMv)
{
    /* Stop ongoing balancing atomically with IRQs off before replacing staged delta limits. */
    uintptr_t uKey = HwiP_disable();

    BmsCore_StopBalance();
    BmsCore_u8ActiveStartMv = u8ActiveStartMv;
    BmsCore_u8ActiveStopMv  = u8ActiveStopMv;
    BmsCore_u8PassiveStopMv = u8PassiveStopMv;
    HwiP_restore(uKey);
}

/**
 * @brief Configure automatic Storage mode delay and passive bleed voltage limits.
 */
void BmsCore_SetStorage(uint32_t u32Minutes, uint16_t u16TargetMv, uint16_t u16FloorMv)
{
    /* Clamp delay minutes so conversion to 10 ms ticks cannot overflow uint32_t. */
    uint32_t  u32MaxMin = UINT32_MAX / BMS_CORE_TICKS_PER_MIN;
    uint32_t  u32SafeMin = (u32Minutes > u32MaxMin) ? u32MaxMin : u32Minutes;
    uintptr_t uKey = HwiP_disable();

    /* Reset pending storage timer whenever user commits new delay or target voltages. */
    BmsCore_u32StorageDelayTicks = u32SafeMin * BMS_CORE_TICKS_PER_MIN;
    BmsCore_u16StorageTargetMv   = u16TargetMv;
    BmsCore_u16BalanceFloorMv    = u16FloorMv;
    BmsCore_bTimingStorage       = false;
    BmsCore_bStorageDue          = false;
    HwiP_restore(uKey);
}

/**
 * @brief Store per-cell and pack voltage trims atomically for application in SWI cycles.
 */
void BmsCore_SetVoltageOffsets(const int16_t *ps16CellOffsetsMv, uint8_t u8Count, int16_t s16PackOffsetMv)
{
    uint8_t   u8Copy = (u8Count <= BMS_AFE_CHANNELS) ? u8Count : BMS_AFE_CHANNELS;
    uintptr_t uKey   = HwiP_disable();
    uint8_t   u8I;

    for (u8I = 0u; u8I < u8Copy; u8I++)
    {
        BmsCore_as16CellOffsetMv[u8I] = (ps16CellOffsetsMv != NULL) ? ps16CellOffsetsMv[u8I] : 0;
    }
    for (; u8I < BMS_AFE_CHANNELS; u8I++)
    {
        BmsCore_as16CellOffsetMv[u8I] = 0;
    }
    BmsCore_s16PackOffsetMv = s16PackOffsetMv;
    HwiP_restore(uKey);
}

/**
 * @brief Store per-thermistor offsets and enable mask atomically for SWI application.
 */
void BmsCore_SetNtcConfig(const int8_t *ps8OffsetC, uint8_t u8Count, uint8_t u8EnabledMask)
{
    uint8_t   u8Copy = (u8Count <= BMS_AFE_NTC_COUNT) ? u8Count : BMS_AFE_NTC_COUNT;
    uintptr_t uKey   = HwiP_disable();
    uint8_t   u8I;

    for (u8I = 0u; u8I < u8Copy; u8I++)
    {
        BmsCore_as8NtcOffsetC[u8I] = (ps8OffsetC != NULL) ? ps8OffsetC[u8I] : 0;
    }
    for (; u8I < BMS_AFE_NTC_COUNT; u8I++)
    {
        BmsCore_as8NtcOffsetC[u8I] = 0;
    }
    BmsCore_u8NtcEnabledMask = (uint8_t)(u8EnabledMask & BMS_AFE_NTC_ALL_MASK);
    HwiP_restore(uKey);
    BmsAfe_SetNtcMask(BmsCore_u8NtcEnabledMask);
}

/**
 * @brief Set manual BLE charge-enable request (DIO23 remains gated by active faults).
 */
void BmsCore_RequestCharge(bool bAllow)
{
    uintptr_t uKey = HwiP_disable();

    BmsCore_bChargeRequested = bAllow;
    
    BmsCore_ApplyCharge();
    HwiP_restore(uKey);
}

/**
 * @brief Read current commanded DIO23 charge MOSFET level.
 */
bool BmsCore_ChargeHigh(void)
{
    return BmsCore_bChargeHigh;
}

/**
 * @brief Read the DIO23 cut-off causes and the per-thermistor open/short/OT/UT state.
 */
void BmsCore_GetChargeStatus(BmsCore_ChargeStatus *pstStatus)
{
    uintptr_t uKey;

    if (pstStatus == NULL)
    {
        return;
    }

    uKey = HwiP_disable(); /* one consistent SWI cycle */
    pstStatus->cutReasons = BmsCore_u8CutReasons;
    pstStatus->openMask   = BmsCore_u8NtcOpen;
    pstStatus->shortMask  = BmsCore_u8NtcShort;
    pstStatus->overMask   = BmsCore_u8NtcOver;
    pstStatus->underMask  = BmsCore_u8NtcUnder;
    HwiP_restore(uKey);
}

/**
 * @brief Set the charge temperature window every thermistor is held to, with its times.
 */
void BmsCore_SetTempLimits(const BmsThresholds *pstThresholds)
{
    uintptr_t uKey;

    if (pstThresholds == NULL)
    {
        return;
    }

    uKey = HwiP_disable(); /* the SWI never sees half a window */
    BmsCore_s16OtTripDc  = pstThresholds->otTripDc;
    BmsCore_s16OtClearDc = pstThresholds->otClearDc;
    BmsCore_s16UtTripDc  = pstThresholds->utTripDc;
    BmsCore_s16UtClearDc = pstThresholds->utClearDc;
    BmsCore_u32OtDetectTicks   = (uint32_t)pstThresholds->otDetectS * BMS_CORE_TICKS_PER_SEC;
    BmsCore_u32OtRecoveryTicks = (uint32_t)pstThresholds->otRecoveryS * BMS_CORE_TICKS_PER_SEC;
    BmsCore_u32UtDetectTicks   = (uint32_t)pstThresholds->utDetectS * BMS_CORE_TICKS_PER_SEC;
    BmsCore_u32UtRecoveryTicks = (uint32_t)pstThresholds->utRecoveryS * BMS_CORE_TICKS_PER_SEC;
    HwiP_restore(uKey);
}

/**
 * @brief Set how long a thermistor must read open or shorted (and valid again).
 */
void BmsCore_SetTempDelay(uint16_t u16DelayMs)
{
    uintptr_t uKey = HwiP_disable();

    BmsCore_u32TempDelayTicks = (uint32_t)u16DelayMs / BMS_CORE_TICK_MS;
    HwiP_restore(uKey);
}

/**
 * @brief Set software COV/CUV recovery debounce delay (config protRecoveryMs).
 */
void BmsCore_SetRecoveryDelay(uint16_t u16DelayMs)
{
    uintptr_t uKey = HwiP_disable();

    BmsCore_u32ProtRecoveryTicks  = ((uint32_t)u16DelayMs + BMS_CORE_TICK_MS - 1u) / BMS_CORE_TICK_MS;
    BmsCore_CancelPending(&BmsCore_stCovSw);
    BmsCore_CancelPending(&BmsCore_stCuvSw);
    BmsCore_stCovRecov.bTiming    = false;
    BmsCore_stCuvRecov.bTiming    = false;
    HwiP_restore(uKey);
}

/**
 * @brief Configure firmware cell, pack and current protection limits and delays.
 */
void BmsCore_SetPackLimits(const BmsThresholds *pstThresholds)
{
    uintptr_t uKey;

    if (pstThresholds == NULL)
    {
        return;
    }

    uKey = HwiP_disable();
    BmsCore_u16CovTripMv          = pstThresholds->covTripMv;
    BmsCore_u16CovClearMv         = pstThresholds->covClearMv;
    BmsCore_u16CuvTripMv          = pstThresholds->cuvTripMv;
    BmsCore_u16CuvClearMv         = pstThresholds->cuvClearMv;
    BmsCore_stCovRecov.bTiming    = false;
    BmsCore_stCovRecov.bRecovered = false;
    BmsCore_stCuvRecov.bTiming    = false;
    BmsCore_stCuvRecov.bRecovered = false;
    BmsCore_u32PackOvTripMv      = (uint32_t)pstThresholds->packOvTrip10mV * 10u;
    BmsCore_u32PackOvClearMv     = (uint32_t)pstThresholds->packOvClear10mV * 10u;
    BmsCore_u32PackUvTripMv      = (uint32_t)pstThresholds->packUvTrip10mV * 10u;
    BmsCore_u32PackUvClearMv     = (uint32_t)pstThresholds->packUvClear10mV * 10u;
    BmsCore_u32PackOvTicks       = (uint32_t)pstThresholds->packOvDelayMs / BMS_CORE_TICK_MS;
    BmsCore_u32PackUvTicks       = (uint32_t)pstThresholds->packUvDelayMs / BMS_CORE_TICK_MS;
    BmsCore_u16ShutdownMv        = pstThresholds->shutdownMv;
    BmsCore_s32OccTripMa         = (int32_t)pstThresholds->occTrip10mA * 10;
    BmsCore_s32OcdTripMa         = (int32_t)pstThresholds->ocd1Trip10mA * 10;
    BmsCore_u32CovDelayTicks     = (uint32_t)pstThresholds->covDelayMs / BMS_CORE_TICK_MS;
    BmsCore_u32CuvDelayTicks     = (uint32_t)pstThresholds->cuvDelayMs / BMS_CORE_TICK_MS;
    BmsCore_CancelPending(&BmsCore_stCovSw);
    BmsCore_CancelPending(&BmsCore_stCuvSw);
    BmsCore_CancelPending(&BmsCore_stPackOv);
    BmsCore_CancelPending(&BmsCore_stPackUv);
    HwiP_restore(uKey);
}

/**
 * @brief Configure runtime early-warning limits from BmsConfig.
 */
void BmsCore_SetWarnLimits(uint16_t u16CovWarnMv, uint16_t u16CuvWarnMv, int16_t s16OtWarnDc, int16_t s16UtWarnDc,
                           uint16_t u16PovWarn10mV, uint16_t u16PuvWarn10mV, uint16_t u16DetectMs,
                           uint16_t u16RecoveryMs)
{
    uintptr_t uKey = HwiP_disable();
    uint8_t   u8Idx;

    BmsCore_u16CovWarnMv         = u16CovWarnMv;
    BmsCore_u16CuvWarnMv         = u16CuvWarnMv;
    BmsCore_s16OtWarnDc          = s16OtWarnDc;
    BmsCore_s16UtWarnDc          = s16UtWarnDc;
    BmsCore_u32PovWarnMv         = (uint32_t)u16PovWarn10mV * 10u;
    BmsCore_u32PuvWarnMv         = (uint32_t)u16PuvWarn10mV * 10u;
    BmsCore_u32WarnDetectTicks   = (uint32_t)u16DetectMs / BMS_CORE_TICK_MS;
    BmsCore_u32WarnRecoveryTicks = (uint32_t)u16RecoveryMs / BMS_CORE_TICK_MS;
    for (u8Idx = 0u; u8Idx < BMS_CORE_WARN_COUNT; u8Idx++)
    {
        BmsCore_astWarnDebounce[u8Idx].u8Pending = BmsCore_astWarnDebounce[u8Idx].bActive ? 1u : 0u;
    }
    HwiP_restore(uKey);
}

/**
 * @brief Return true while a BMS fault (BMS_FAULT_MASK_BMS) is active: fault buzzer.
 */
bool BmsCore_HasActiveFault(void)
{
    return BmsCore_bActiveFault;
}

/**
 * @brief Return active early-warning bitmask (BMS_CORE_WARN_*).
 */
uint8_t BmsCore_WarningMask(void)
{
    return BmsCore_u8WarnMask;
}

bool BmsCore_ButtonFlag(void)
{
    uintptr_t uKey  = HwiP_disable();
    bool      bFlag = (BmsCore_bPressSeen == true) &&
                      (((BmsCore_u32Tick - BmsCore_u32PressTick) < (BMS_CORE_BUTTON_FLAG_MS / BMS_CORE_TICK_MS)) ||
                       (BmsCore_eBtnState == BMSCORE_BTN_WAKE_HOLD) || (BmsCore_eBtnState == BMSCORE_BTN_DISPLAY_HOLD));

    BmsCore_bPressSeen = bFlag; /* the tick may wrap before the next press */
    HwiP_restore(uKey);
    return bFlag;
}

bool BmsCore_TakeShutdown(void)
{
    uintptr_t uKey = HwiP_disable();
    bool      bDue = (BmsCore_u8ShutdownTries != 0u);

    if (bDue == true)
    {
        BmsCore_u8ShutdownTries--;
    }
    HwiP_restore(uKey);
    return bDue;
}

bool BmsCore_TakeFaultEvent(BmsCore_FaultEvent *pstOut, uint32_t *pu32AgeS)
{
    uintptr_t uKey = HwiP_disable();
    bool      bAny = (BmsCore_u8FaultEvCount != 0u);

    if (bAny == true)
    {
        *pstOut   = BmsCore_astFaultEv[BmsCore_u8FaultEvHead];
        *pu32AgeS = (BmsCore_u32Tick - pstOut->u32Tick) / BMS_CORE_TICKS_PER_SEC;
        BmsCore_u8FaultEvHead = (uint8_t)((BmsCore_u8FaultEvHead + 1u) % BMS_CORE_FAULT_EVENTS);
        BmsCore_u8FaultEvCount--;
    }
    HwiP_restore(uKey);
    return bAny;
}

/**
 * @brief Copy the latest completed AFE reading snapshot using a lock-free seqlock.
 */
bool BmsCore_GetReading(BmsAfe_Reading *pstOut)
{
    uint32_t u32Before;
    uint8_t  u8Try;

    /* Reject null buffer or requests before the first AFE cycle publishes. */
    if ((pstOut == NULL) || (BmsCore_bHaveReading == false))
    {
        return false;
    }

    /* Lock-free seqlock retry: copy snapshot only while SWI is not mutating it (even seq). */
    for (u8Try = 0u; u8Try < BMS_CORE_READ_TRIES; u8Try++)
    {
        u32Before = BmsCore_u32Seq;
        if ((u32Before & 1u) != 0u)
        {
            continue;
        }

        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        *pstOut = BmsCore_stSnapshot;
        BmsCore_Compose(pstOut);
        __atomic_signal_fence(__ATOMIC_SEQ_CST);

        /* Succeed only if SWI did not start another write mid-copy. */
        if (BmsCore_u32Seq == u32Before)
        {
            return true;
        }
    }

    return false;
}

/**
 * @brief Query whether BmsCore_Start() has completed initialization.
 */
bool BmsCore_IsRunning(void)
{
    return BmsCore_bRunning;
}

/**
 * @brief Return saturating MCU uptime in whole seconds from the 64-bit ClockP tick.
 */
uint32_t BmsCore_UptimeSeconds(void)
{
    uint8_t  u8Wraps;
    uint32_t u32Ticks;

    /* Sample wrap byte + 32-bit tick coherently across potential SWI updates. */
    do
    {
        u8Wraps  = BmsCore_u8TickWraps;
        u32Ticks = BmsCore_u32Tick;
    } while (u8Wraps != BmsCore_u8TickWraps);

    /* Saturate cleanly at UINT32_MAX after ~136 years instead of wrapping seconds. */
    if (u8Wraps >= 100u)
    {
        return UINT32_MAX;
    }

    return (uint32_t)((((uint64_t)u8Wraps << 32) | u32Ticks) / BMS_CORE_TICKS_PER_SEC);
}

/**
 * @brief Return MCU uptime in milliseconds (10 ms resolution, wraps at 49.7 days).
 */
uint32_t BmsCore_UptimeMs(void)
{
    return BmsCore_u32Tick * BMS_CORE_TICK_MS;
}

/**
 * @brief Service task-context AFE operations (reopening wedged I2C driver) safely.
 */
void BmsCore_ServiceFromTask(void)
{
    if (BmsAfe_NeedsRecovery() == true)
    {
        BmsAfe_Recover();
        SwiP_post(&BmsCore_stSwi);
    }
}

/**
 * @brief Publish BLE connection state to the core acquisition engine.
 */
void BmsCore_SetConnected(bool bConnected)
{
    BmsCore_bConnected = bConnected;
    SwiP_post(&BmsCore_stSwi);
}

/**
 * @brief Check whether the acquisition engine is currently running in 5 s low-power mode.
 */
bool BmsCore_LowPower(void)
{
    return BmsAfe_LowPower();
}

/**
 * @brief Return diagnostic count of one-shot standby ClockP waits armed since boot.
 */
uint32_t BmsCore_Waits(void)
{
    return BmsCore_u32Waits;
}

/**
 * @brief Return saturating count of falling ALERT edges observed while awake.
 */
uint32_t BmsCore_AlertEdges(void)
{
    return BmsCore_u32AlertEdges;
}

/**
 * @brief Return the current debounced SW1 hold duration in whole seconds.
 */
uint16_t BmsCore_ButtonSeconds(void)
{
    return BmsCore_u16ButtonSeconds;
}

/**
 * @brief Return total debounced display button presses since boot (excluding Sleep wakes).
 */
uint32_t BmsCore_ButtonPresses(uint32_t *pu32LastPressMs)
{
    /* Disable IRQs briefly so press count and timestamp match atomically against SWI. */
    uintptr_t uKey      = HwiP_disable();
    uint32_t  u32Presses = BmsCore_u32ButtonPresses;

    if (pu32LastPressMs != NULL)
    {
        *pu32LastPressMs = BmsCore_u32DisplayPressMs;
    }

    HwiP_restore(uKey);
    return u32Presses;
}

uint16_t BmsCore_BalanceMask(void)
{
    uintptr_t uKey = HwiP_disable();
    uint16_t  u16Mask = BmsCore_u16BalMask;

    HwiP_restore(uKey);
    return u16Mask;
}

uint16_t BmsCore_StorageTarget(void)
{
    return (uint16_t)BmsCore_StorageTargetMv();
}

BmsCore_StorageAnswer BmsCore_RequestStorage(bool bEnter)
{
    BmsCore_StorageAnswer eAnswer = BMS_CORE_STORAGE_OK;
    const BmsAfe_Reading *pstNow  = &BmsCore_stSnapshot;
    int16_t               s16Min;
    int16_t               s16Max;
    uintptr_t             uKey;

    if ((BmsCore_bRunning == false) || (BmsCore_bHaveReading == false))
    {
        return BMS_CORE_STORAGE_NOT_IDLE;
    }

    uKey = HwiP_disable();

    if (bEnter == false)
    {
        BmsCore_bStorageStart = false;
        BmsCore_bStorageStop  = true;
    }
    else if (BmsCore_bStorage == true)
    {
        BmsCore_bStorageStop  = false;
        BmsCore_bStorageStart = true; /* already running: now it no longer depends on the timer */
    }
    else if ((pstNow->model.sampleValid == false) || (pstNow->model.ready == 0u) ||
             ((pstNow->model.batteryState != BMS_CORE_CHART_STANDBY) &&
              (pstNow->model.batteryState != BMS_CORE_CHART_SLEEP)))
    {
        eAnswer = BMS_CORE_STORAGE_NOT_IDLE;
    }
    else if (BmsCore_HasDisqualifyingFault(pstNow) == true)
    {
        eAnswer = BMS_CORE_STORAGE_FAULT;
    }
    else if (BmsCore_AnyCellAbove(pstNow, (int32_t)BmsCore_StorageTargetMv() + BMS_CORE_STORAGE_HYST_MV) == false)
    {
        eAnswer = BMS_CORE_STORAGE_AT_TARGET;
    }
    else if ((BMS_PASSIVE_BALANCER_ENABLED == 0) || (BmsCore_bDieHot == true) ||
             (BmsCore_IsBalanceSafe(pstNow, &s16Min, &s16Max) == false))
    {
        eAnswer = BMS_CORE_STORAGE_BLOCKED;
    }
    else
    {
        BmsCore_bStorageStop  = false;
        BmsCore_bStorageStart = true;
    }

    HwiP_restore(uKey);

    return eAnswer;
}

uint8_t BmsCore_NtcEnabledMask(void)
{
    uintptr_t uKey = HwiP_disable();
    uint8_t   u8Mask = BmsCore_u8NtcEnabledMask;

    HwiP_restore(uKey);
    return u8Mask;
}

uint8_t BmsCore_ConfigWindowState(void)
{
    uintptr_t             uKey;
    const BmsAfe_Reading *pstLatest;
    uint8_t               u8State;
    bool                  bOk;

    if ((BmsCore_bRunning == false) || (BmsCore_bHaveReading == false))
    {
        return 0u;
    }

    uKey = HwiP_disable();
    pstLatest = BmsAfe_Latest();
    bOk = (pstLatest->model.sampleValid == true) && (pstLatest->model.ready != 0u) &&
          (pstLatest->storageActive == false);
    u8State = pstLatest->model.batteryState;
    HwiP_restore(uKey);

    if (bOk == false)
    {
        return 0u;
    }

    return (u8State == BMS_CORE_CHART_STANDBY) ? 1u : ((u8State == 5u) ? 2u : 0u);
}

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
bool BmsCore_TriggerSw1Confirm(void)
{
    uintptr_t             uKey;
    const BmsAfe_Reading *pstLatest;
    bool                  bOk = false;

    if ((BmsCore_bRunning == false) || (BmsCore_bHaveReading == false))
    {
        return false;
    }

    uKey = HwiP_disable();
    pstLatest = BmsAfe_Latest();
    if ((BmsCore_bStorage == false) && (BmsCore_bConnected == true) &&
        (pstLatest->model.sampleValid == true) && (pstLatest->model.batteryState == BMS_CORE_CHART_STANDBY))
    {
        BmsCore_u32Sw1ConfirmTick  = BmsCore_u32Tick;
        BmsCore_bSw1ConfirmPending = true;
        bOk                        = true;
    }
    HwiP_restore(uKey);

    if (bOk == true)
    {
        SwiP_post(&BmsCore_stSwi);
    }

    return bOk;
}
#endif
