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
 *
 *                 10 ms ClockP tick, I2C completion, SW1 or ALERT edge
 *                                       |
 *                              BmsCore_SwiHandler()          (highest priority SWI; interrupts the BLE task)
 *                                       |
 *             BmsCore_StepButtonSm(): debounce SW1 (30 ms), wake or display press
 *                                       |
 *             BmsAfe_Step(): next piece of I2C work (bq76952_sm.c)
 *               |                                   |
 *               | the 16 cells have arrived         | a whole cycle is in core_snapshot
 *               v                                   v
 *      BmsCore_OnCellsReady()               BmsCore_ApplyPostCycleTrims()   offsets, NTC mask
 *        trims, charger skew                        |
 *        Battery_Process(): state, SOC       BmsCore_CheckCharge()           every fault, DIO23
 *        BmsCore_EvalStorage()                      |
 *                                           BmsCore_UpdateAwakeHold()       a fault prevents Sleep
 *                                                   |
 *                                           BmsCore_UpdateBalanceSm()       which cells bleed
 *                                                   |
 *                                           low power on or off?
 *                                       |
 *             no cycle for 10 s: BMS_FAULT_AFE_LOST
 *                                       |
 *             BmsCore_FreezeFaults(): a fault rose or cleared -> copy the reading for the log
 *                                       |
 *             BmsCore_PlanClock(): 10 ms tick, or in low power one wait until the next reading
 *
 * BmsCore_CheckCharge() in detail (all limits come from BmsThresholds):
 *
 *   cell OV/UV: AFE status, plus an exact 1 mV check here ---+
 *   overcurrent and sensor (current build only) -------------+
 *   open wire (AFE) -----------------------------------------+--> cut (BMS_CORE_CUT_*)
 *   six thermistors: open, short, OT, UT --------------------+         |
 *   pack OV/UV from the stack voltage -----------------------+   Discharge: nothing new may cut
 *                                                                open wire: only in Charge
 *                                                                      |
 *                                                          DIO23 Low = charging stopped, until the
 *                                                          fault that caused it has cleared
 *
 * How the BLE task reads core_snapshot safely (BmsCore_GetReading): core_seq is odd while the SWI writes.
 * The reader copies, then compares core_seq before and after; if it changed or was odd, it copies again.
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
#include "1_Init/bms_build_config.h"
#include "6_SOC_Indicator/bms_features.h"
#include "bms_faults.h"

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

#define BMS_CORE_TICK_US         (BMS_CORE_TICK_MS * 1000u)
#define BMS_CORE_TICKS_PER_SEC   (1000u / BMS_CORE_TICK_MS)
#define BMS_CORE_TICKS_PER_MIN   (60u * BMS_CORE_TICKS_PER_SEC)
#define BMS_CORE_SWI_PRIORITY    (0u)
#define BMS_CORE_READ_TRIES      (8u)
#define BMS_CORE_MIN_WAIT        (3u)
#define BMS_CORE_BTN_DEBOUNCE_TK (3u)
#define BMS_CORE_WAKE_FAST_TICKS (100u)

#define BMS_CORE_AFE_SSA_CUV_BIT      (0x04u)
#define BMS_CORE_AFE_SSA_COV_BIT      (0x08u)
#define BMS_CORE_AFE_SSA_OCC_BIT      (0x10u)
#define BMS_CORE_AFE_SSC_COVL_BIT     (0x10u)   /* Safety Status C COVL only                    */
#define BMS_CORE_AFE_FAULT_BLOCK_MASK (1u << 0) /* COV/COVL only (no peripheral/discharge) */

#define BMS_CORE_BAL_MIN_TEMP_DC (100)
#define BMS_CORE_BAL_MAX_TEMP_DC (600)
#define BMS_CORE_AFE_STALE_TICKS (500u)  /* 5 s without a completed AFE cycle: the stored state is old */
#define BMS_CORE_AFE_LOST_TICKS  (1000u) /* 10 s: BMS_FAULT_AFE_LOST                         */
/* Overcurrent (current build), checked on every new CC3 reading, one a second awake. */
#define BMS_CORE_OC_DELAY_TICKS (50u)   /* a second reading over the limit confirms it      */
#define BMS_CORE_OCC_HOLD_TICKS (3000u) /* the cut itself stops the current: retry after 30 s */
/* Current sensor check (current build), see BmsCore_StepSensor. */
#define BMS_CORE_SENSOR_MAX_MA    (320000)  /* near the +-327 A end of the range: not a real current   */
#define BMS_CORE_SENSOR_ZERO_MA   (200)     /* under this no current flows                              */
#define BMS_CORE_SENSOR_REAL_MA   (1000)    /* over this the sensor evidently works                     */
#define BMS_CORE_SENSOR_COUNT     (3u)      /* readings in a row                                        */
#define BMS_CORE_SENSOR_MOVE_MV   (150)     /* average cell, without a current                          */
#define BMS_CORE_SENSOR_STILL_MV  (20)      /* ... and this little over a whole window ends the fault   */
#define BMS_CORE_SENSOR_SETTLE_TK (6000u)   /* 60 s: the cells jump when a current stops                */
#define BMS_CORE_SENSOR_REST_TK   (60000u)  /* 10 min: cells rise by themselves after a discharge       */
#define BMS_CORE_SENSOR_WINDOW_TK (180000u) /* 30 min */
/* Shutdown voltage (protection field 24). */
#define BMS_CORE_SHUTDOWN_HOLD_TK (3000u)               /* 30 s under it, resting                                   */
#define BMS_CORE_SHUTDOWN_BOOT_TK (30000u)              /* never in the first 5 min: time to charge an empty pack   */
#define BMS_CORE_SHUTDOWN_TRIES   (5u)                  /* the AFE stays on while a charger holds it: give up       */
#define BMS_CORE_PACK_MIN_MV      (5000u)               /* under 5 V: no reading, not a pack voltage */
#define BMS_CORE_LEVEL_MAX_CELLS  BMS_BOARD_BALANCE_MAX /* Standby levelling: never two neighbours (die/NTC protected) */
#define BMS_CORE_STORAGE_MAX_CELLS                                                                                     \
    BMS_BOARD_BALANCE_MAX                    /* Storage: the same (guarded by 70 C die & NTC OT)           */
#define BMS_CORE_BAL_HOLD_MV       (10)      /* a bleeding cell keeps its slot unless beaten by 10 mV  */
#define BMS_CORE_DIE_HOT_DC        (700)     /* AFE die >= 70.0 C: pause all balancing               */
#define BMS_CORE_DIE_COOL_DC       (600)     /* ... until it is back <= 60.0 C                         */
#define BMS_CORE_LEVEL_CONFIRM     (10u)     /* cycles (1 s awake) a limit must hold before a start or a stop */
#define BMS_CORE_BAL_WARM_DC       (120)     /* Standby levelling paused at <= 10.0 C goes on from 12.0 C */
#define BMS_CORE_BAL_COOL_DC       (550)     /* ... paused at >= 60.0 C goes on from 55.0 C               */
#define BMS_CORE_BAL_PAUSE_TICKS   (180000u) /* 30 min: Standby is held this long for a paused one    */
#define BMS_CORE_LEVEL_MIN_STOP_MV (5u)      /* levelling always ends at a 5 mV spread or more           */
#define BMS_CORE_STORAGE_HYST_MV   (10)      /* Storage starts only with a cell 10 mV above its target   */
#define BMS_CORE_STORAGE_EXIT_S    (10u)     /* SW1 held this long leaves Storage for Standby            */

#if defined(__clang__) || defined(__GNUC__)
#define BMS_CORE_NOINLINE __attribute__((noinline))
#else
#define BMS_CORE_NOINLINE
#endif

/* Charger balance-lead skew (BmsCore_CorrectSkew): a cell this far from the pack median joins
 * a run; a run is skew only with two adjacent cells this far from it in opposite directions,
 * and only while the chart is in Charge or CC3 shows at least this charge current. */
#define BMS_CORE_SKEW_MEMBER_MV (25)
#define BMS_CORE_SKEW_STRONG_MV (150)
#define BMS_CORE_SKEW_CHARGE_MA (50)

#define BMS_CORE_CHART_STANDBY   (0u)
#define BMS_CORE_CHART_DISCHARGE (2u)
#define BMS_CORE_CHART_CHARGE    (3u)
#define BMS_CORE_CHART_SLEEP     (11u)
#define BMS_CORE_CHART_STORAGE   (12u)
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

static ClockP_Struct core_clock;
static SwiP_Struct core_swi;
static bool core_running;
static uint32_t core_clockPeriod;
static uint64_t core_startTicks;
static bool core_waiting;
static bool core_lowPowerWanted;
static volatile uint32_t core_waits;
static GPIO_PinConfig core_alertConfig;
static bool core_alertParked;
static volatile bool core_connected;
static volatile uint32_t core_tick;
static volatile uint8_t core_tickWraps;
static volatile uint32_t core_alertEdges;

/* SW1 button state machine variables. */
static BmsCore_BtnState_t core_btnState = BMSCORE_BTN_IDLE;
static volatile uint16_t core_buttonSeconds;
static volatile uint32_t core_displayPressMs;
static volatile uint32_t core_buttonPresses;
static uint32_t core_btnChangeTick;
static uint32_t core_btnPressedTick;
static uint32_t core_wakeTick;
static volatile uint16_t core_holdSeconds; /* SW1 held, s, for any press (wake ones too) */
static bool core_rawPressed;
static bool core_wakePending;

/* Seqlock snapshot protection. */
static volatile uint32_t core_seq;
static volatile bool core_haveReading;
static BmsAfe_Reading core_snapshot; /* the last completed cycle: stored by the engine, then trimmed here */

/* DIO23 charge cutoff state (starts High at boot per SysConfig). */
static bool core_chargeBlocked;
static bool core_chargeRequested = true;
static volatile bool core_chargeHigh = true;
static uint32_t core_cycleTick;          /* tick of the last completed AFE cycle     */
static volatile bool core_afeLost;       /* no AFE cycle for BMS_CORE_AFE_LOST_TICKS */
static uint8_t core_cutAfe;              /* BMS_CORE_CUT_CELL_OV / _OCC from the AFE */
static volatile uint8_t core_cutReasons; /* BMS_CORE_CUT_* while DIO23 is Low        */

/* Charge temperature window on all six thermistors (SWI reads, the BLE task writes with
 * interrupts off). Defaults match BmsThresholds_Defaults and the AFE OTC delay. */
static int16_t core_otTripDc = 600;
static int16_t core_otClearDc = 550;
static int16_t core_utTripDc = 0;
static int16_t core_utClearDc = 50;
static uint32_t core_tempDelayTicks = 10000u / BMS_CORE_TICK_MS; /* open or shorted sensor */
static uint32_t core_otDetectTicks = 10u * BMS_CORE_TICKS_PER_SEC;
static uint32_t core_otRecoveryTicks = 10u * BMS_CORE_TICKS_PER_SEC;
static uint32_t core_utDetectTicks = 10u * BMS_CORE_TICKS_PER_SEC;
static uint32_t core_utRecoveryTicks = 10u * BMS_CORE_TICKS_PER_SEC;
static volatile uint8_t core_ntcOpen;              /* bit n: ntcDc[n] open circuit             */
static volatile uint8_t core_ntcShort;             /* bit n: ntcDc[n] short circuit            */
static volatile uint8_t core_ntcOver;              /* bit n: ntcDc[n] charge overtemperature   */
static volatile uint8_t core_ntcUnder;             /* bit n: ntcDc[n] charge undertemperature  */
static uint8_t core_ntcPending[BMS_AFE_NTC_COUNT]; /* state it is heading to */
static uint32_t core_ntcSince[BMS_AFE_NTC_COUNT];  /* tick it started heading */

/* Exact 1 mV software recovery state for AFE-quantized COV/CUV flags:
 * - BQ76907 (6S): 0x9035/0x9031 hysteresis steps are 50/100/200 mV (min 50 mV).
 * - BQ76952 (14S): 0x9278/0x9275 step in 50.6 mV and 0x927C/0x927B clamp to >= 101.2 mV. */
typedef struct
{
    bool timing;
    bool recovered;
    uint32_t sinceTick;
} BmsCore_HwRecover_t;

static uint16_t core_covTripMv = 4400u;
static uint16_t core_covClearMv = 4350u;
static uint16_t core_cuvTripMv = 2800u;
static uint16_t core_cuvClearMv = 3000u;
static uint32_t core_protRecoveryTicks = 10000u / BMS_CORE_TICK_MS;
static BmsCore_HwRecover_t core_covRecov;
static BmsCore_HwRecover_t core_cuvRecov;

/* Firmware Pack OV / UV state (BQ76952 lacks hardware pack-voltage protection registers). */
typedef struct
{
    bool active;
    uint8_t pending;
    uint32_t sinceTick;
} BmsCore_PackDebounce_t;

static uint32_t core_packOvTripMv = 52800u;
static uint32_t core_packOvClearMv = 52200u;
static uint32_t core_packUvTripMv = 33600u;
static uint32_t core_packUvClearMv = 36000u;
static uint32_t core_packOvTicks = 6700u / BMS_CORE_TICK_MS;
static uint32_t core_packUvTicks = 6700u / BMS_CORE_TICK_MS;
static uint32_t core_covDelayTicks = 6700u / BMS_CORE_TICK_MS;
static uint32_t core_cuvDelayTicks = 6700u / BMS_CORE_TICK_MS;
static int32_t core_occTripMa = 35000;
static int32_t core_ocdTripMa = 110000;
static uint32_t core_currentCycle; /* CC3 reading already checked            */
static volatile uint32_t core_currentActiveMask;
static BmsCore_PackDebounce_t core_occ;
static BmsCore_PackDebounce_t core_ocd;
static BmsCore_PackDebounce_t core_ntcLost; /* an enabled thermistor is open or short  */
static BmsCore_PackDebounce_t core_covSw;
static BmsCore_PackDebounce_t core_cuvSw;
static volatile uint32_t core_swVoltActiveMask;
static BmsCore_PackDebounce_t core_packOv;
static BmsCore_PackDebounce_t core_packUv;
static volatile uint32_t core_packActiveMask;
static volatile uint32_t core_ntcActiveMask;
static volatile uint32_t core_packLatchedMask;
static volatile uint32_t core_packFaultEdges;
static volatile uint32_t core_packFaultClearEdges;
/* Faults that rose or cleared, each with the reading that showed it (oldest first, a ring). */
static BmsCore_FaultEvent core_faultEv[BMS_CORE_FAULT_EVENTS];
static uint8_t core_faultEvHead;
static volatile uint8_t core_faultEvCount;

/* Early warning thresholds (from BmsConfig, SWI reads, BLE task writes under IRQ lock). */
#define BMS_CORE_WARN_CELL_HYST_MV (10)
#define BMS_CORE_WARN_TEMP_HYST_DC (10)
#define BMS_CORE_WARN_PACK_HYST_MV (100u)
#define BMS_CORE_WARN_COUNT        (6u)
static uint16_t core_covWarnMv = 4360u;
static uint16_t core_cuvWarnMv = 3000u;
static int16_t core_otWarnDc = 550;
static int16_t core_utWarnDc = 50;
static uint32_t core_povWarnMv = 52320u;
static uint32_t core_puvWarnMv = 36000u;
static uint32_t core_warnDetectTicks = 2000u / BMS_CORE_TICK_MS;
static uint32_t core_warnRecoveryTicks = 2000u / BMS_CORE_TICK_MS;
static BmsCore_PackDebounce_t core_warnDebounce[BMS_CORE_WARN_COUNT];
static volatile uint8_t core_warnMask;
static volatile bool core_activeFault;

/* Runtime cell and pack voltage trims from BmsConfig (SWI reads, BLE task writes under IRQ lock). */
static int16_t core_cellOffsetMv[BMS_AFE_CHANNELS];
static int16_t core_packOffsetMv;
static int8_t core_ntcOffsetC[BMS_AFE_NTC_COUNT];
static uint8_t core_ntcEnabledMask = BMS_AFE_NTC_ALL_MASK;

/* Storage and cell-balancing state machine variables. */
static uint32_t core_storageDelayTicks;
static uint32_t core_sleepStartedTick;
static uint16_t core_storageTargetMv;
static uint16_t core_balanceFloorMv;
static bool core_timingStorage;
static bool core_storageDue;
static bool core_storage;               /* latched Storage state (SWI only)          */
static bool core_manualStorage;         /* started by command: independent of autoStorageMinutes */
static volatile bool core_storageStart; /* command waiting for the next reading     */
static volatile bool core_storageStop;
static bool core_storageBleed; /* Storage is draining a cell: stay awake    */
#if (BMS_SW1_TEST_CMD_ENABLED == 1)
static volatile bool core_sw1ConfirmPending;
static volatile uint32_t core_sw1ConfirmTick;
#endif

/* Standby passive levelling (SWI only, thresholds set from the BLE task). */
static uint16_t core_levelStartMv;
static uint16_t core_levelStopMv;
static bool core_levelling;
static uint8_t core_levelConfirm;
static uint8_t core_stopConfirm;
static bool core_balPaused;    /* a fault or a temperature interrupted it: go on after it */
static bool core_pausedActive; /* ... it was the active balancer                          */
static bool core_balTempHold;  /* out of the balancing temperatures (hysteresis)          */
static uint32_t core_balPauseTick;

static uint16_t core_balMask; /* last mask requested from the AFE          */
static bool core_dieHot;      /* AFE die too hot to balance (hysteresis)   */

/* A BMS fault keeps the board awake (SWI only). */
static bool core_awakeHold;

/* Current sensor check (SWI only). */
static bool core_sensorFault;
static bool core_sensorZero; /* no current since core_sensorZeroTick      */
static bool core_sensorBase; /* core_sensorBaseMv is set                  */
static uint8_t core_sensorHigh;
static uint8_t core_sensorReal;
static int32_t core_sensorBaseMv;
static uint32_t core_sensorZeroTick;
static uint32_t core_sensorBaseTick;

/* Shutdown voltage. */
static uint16_t core_shutdownMv; /* 0 = off */
static BmsCore_PackDebounce_t core_shutdown;
static volatile uint8_t core_shutdownTries;

static volatile bool core_pressSeen; /* core_pressTick is set */
static volatile uint32_t core_pressTick;

static BmsCore_BalStage_t core_balStage = BMSCORE_BAL_IDLE;
static uint8_t core_activeStartMv;
static uint8_t core_activeStopMv;
static uint8_t core_passiveStopMv;
static bool core_activeEnabled;
static uint32_t core_balCheckedTick;

/*============================================================================*/
/*                             BUTTON & ALERT                                 */
/*============================================================================*/

/**
 * @brief GPIO callback on falling ALERT edge while awake.
 *
 * @param[in] indexValue  GPIO pin index (unused).
 */
static void BmsCore_AlertEdgeIsr(uint_least8_t indexValue)
{
    (void)indexValue;

    if (core_alertEdges < UINT32_MAX)
    {
        core_alertEdges++;
    }
}

/**
 * @brief GPIO callback on falling SW1 edge to wake the BMS SWI from standby.
 *
 * @param[in] indexValue  GPIO pin index (unused).
 */
static void BmsCore_ButtonEdgeIsr(uint_least8_t indexValue)
{
    (void)indexValue;
    SwiP_post(&core_swi);
}

/**
 * @brief Handle a debounced SW1 press: classify as Sleep wake or display gesture.
 *
 * @param[in] tick  Current 10 ms tick count.
 */
static void BmsCore_OnButtonPressed(uint32_t tick)
{
    /* Anchor hold timer at the first bounce-free low edge. */
    core_btnPressedTick = core_btnChangeTick;
    core_pressTick = tick;
    core_pressSeen = true;

    /* While in chart Sleep, isolate SW1 as a pure wakeup/telemetry burst gesture. */
    if (BmsChart_InSleep() == true)
    {
        core_wakePending = true;
        core_wakeTick = tick;
        core_btnState = BMSCORE_BTN_WAKE_HOLD;
        return;
    }

    /* Otherwise record an interactive press for the UART2 SOC display. */
    core_displayPressMs = core_btnPressedTick * BMS_CORE_TICK_MS;
    if (core_buttonPresses < UINT32_MAX)
    {
        core_buttonPresses++;
    }
    core_btnState = BMSCORE_BTN_DISPLAY_HOLD;
}

/**
 * @brief Whole seconds SW1 has been held since the debounced press, saturating.
 *
 * @param[in] tick  Current 10 ms tick count.
 */
static uint16_t BmsCore_HeldSeconds(uint32_t tick)
{
    uint32_t heldS = (tick - core_btnPressedTick) / BMS_CORE_TICKS_PER_SEC;

    return (heldS > UINT16_MAX) ? UINT16_MAX : (uint16_t)heldS;
}

#define BMS_CORE_SW1_PRESSED_LEVEL (0u) /* SW1 pulls pin LOW when pressed (pull-up when released) */

static bool BmsCore_Sw1Pressed(void)
{
    return (GPIO_read(CONFIG_GPIO_PUSH_IN) == BMS_CORE_SW1_PRESSED_LEVEL);
}

/**
 * @brief Advance the SW1 debounce and wake/display state machine each 10 ms tick.
 *
 * @param[in] tick  Current 10 ms tick count.
 */
static void BmsCore_StepButtonSm(uint32_t tick)
{
    /* Sample active-low SW1 GPIO and restart debounce timer whenever pin state toggles. */
    bool pressed = BmsCore_Sw1Pressed();
    bool stable;

    if (pressed != core_rawPressed)
    {
        core_rawPressed = pressed;
        core_btnChangeTick = tick;
    }

    /* Require >= 30 ms (3 ticks) of unchanged level before acting on an edge. */
    stable = ((tick - core_btnChangeTick) >= BMS_CORE_BTN_DEBOUNCE_TK);

    switch (core_btnState)
    {
        case BMSCORE_BTN_IDLE:
            /* Wait in IDLE with hold timer zeroed until a press is seen (debounced or starting). */
            core_buttonSeconds = 0u;
            core_holdSeconds = 0u;
            if ((pressed == true) && (stable == true))
            {
                BmsCore_OnButtonPressed(tick);
            }
            else if (pressed == true)
            {
                core_btnState = BMSCORE_BTN_DEBOUNCE;
            }
            break;

        case BMSCORE_BTN_DEBOUNCE:
            /* Reject transient glitches on release; promote stable low holds to active press. */
            if (stable == false)
            {
                break;
            }
            if (pressed == false)
            {
                core_btnState = BMSCORE_BTN_IDLE;
                break;
            }
            BmsCore_OnButtonPressed(tick);
            break;

        case BMSCORE_BTN_WAKE_HOLD:
            /* Wake holds never count toward configuration confirmation or display presses. */
            core_buttonSeconds = 0u;
            if ((pressed == false) && (stable == true))
            {
                core_holdSeconds = 0u;
                core_btnState = BMSCORE_BTN_IDLE;
                break;
            }
            core_holdSeconds = BmsCore_HeldSeconds(tick); /* Storage exit only */
            break;

        case BMSCORE_BTN_DISPLAY_HOLD:
        default:
            /* Clear hold counter on release; otherwise expose elapsed whole seconds for config/cycle reset. */
            if ((pressed == false) && (stable == true))
            {
                core_buttonSeconds = 0u;
                core_holdSeconds = 0u;
                core_btnState = BMSCORE_BTN_IDLE;
                break;
            }
            core_buttonSeconds = BmsCore_HeldSeconds(tick);
            core_holdSeconds = core_buttonSeconds;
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
    SwiP_post(&core_swi);
}

/**
 * @brief Update the wrap-safe 10 ms tick counter from the 64-bit RTC-backed ClockP time.
 */
static void BmsCore_AdvanceTick(void)
{
    /* Compute exact 10 ms ticks elapsed from 64-bit RTC-backed ClockP monotonic time. */
    uint64_t elapsed = (ClockP_getSystemTicks64() - core_startTicks) / core_clockPeriod;
    uint32_t wraps = (uint32_t)(elapsed >> 32);
    /* Atomically update split wrap + low-32-bit tick words for task-context readers. */
    uintptr_t key = HwiP_disable();

    core_tick = (uint32_t)elapsed;
    core_tickWraps = (wraps > 100u) ? 100u : (uint8_t)wraps;
    HwiP_restore(key);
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
    SwiP_post(&core_swi);
}

/**
 * @brief Arm the periodic 10 ms ClockP tick for awake operation.
 */
static void BmsCore_StartPeriodicClock(void)
{
    ClockP_Handle clock = ClockP_handle(&core_clock);

    /* Avoid stopping/restarting when 10 ms periodic mode is already running. */
    if ((core_waiting == false) && (ClockP_isActive(clock) == true))
    {
        return;
    }

    /* Reprogram ClockP for continuous 10 ms ticks during active BMS/I2C/SW1 phases. */
    ClockP_stop(clock);
    ClockP_setPeriod(clock, core_clockPeriod);
    ClockP_setTimeout(clock, core_clockPeriod);
    ClockP_start(clock);
    core_waiting = false;
}

/**
 * @brief Arm a one-shot ClockP timeout for @p ticks (10 ms each) so MCU enters standby.
 *
 * @param[in] ticks  Number of 10 ms ticks until next AFE cycle.
 */
static void BmsCore_WaitTicks(uint32_t ticks)
{
    ClockP_Handle clock = ClockP_handle(&core_clock);
    /* Prevent 32-bit ClockP tick multiplication overflow on very long idle waits. */
    uint32_t maxTicks = UINT32_MAX / core_clockPeriod;
    uint32_t capped = (ticks > maxTicks) ? maxTicks : ticks;

    /* Switch ClockP to single one-shot alarm (period = 0) so CC2340 sleeps between AFE scans. */
    ClockP_stop(clock);
    ClockP_setPeriod(clock, 0u);
    ClockP_setTimeout(clock, capped * core_clockPeriod);
    ClockP_start(clock);
    core_waiting = true;

    if (core_waits < UINT32_MAX)
    {
        core_waits++;
    }
}

/**
 * @brief Park or restore the ALERT input pin for low-power standby operation.
 *
 * @param[in] park  True to disable buffer/pull during Sleep; false to restore interrupt.
 */
static void BmsCore_ParkAlert(bool park)
{
    /* Skip reconfiguration when pin state already matches target mode. */
    if (park == core_alertParked)
    {
        return;
    }

    /* Park high-Z in low power so ALERT edges cannot wake standby; restore SysConfig pull/IRQ when awake. */
    if (park == true)
    {
        GPIO_disableInt(CONFIG_GPIO_ALERT_IN);
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, GPIO_CFG_NO_DIR);
    }
    else
    {
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, core_alertConfig);
        GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
        GPIO_enableInt(CONFIG_GPIO_ALERT_IN);
    }

    core_alertParked = park;
}

/**
 * @brief Plan the next ClockP wakeup interval (10 ms awake or one-shot standby wait).
 */
static void BmsCore_PlanClock(void)
{
    uint32_t idleTicks = BmsAfe_IdleTicks(core_tick);
    bool buttonUp = (core_rawPressed == false) && (core_btnState == BMSCORE_BTN_IDLE);
    bool lowPower = BmsAfe_LowPower();

    /* Park/restore ALERT pin so autonomous interrupts cannot drain current or wake standby. */
    BmsCore_ParkAlert(lowPower);

    /* Only switch to a long one-shot standby wait when idle, in low power (2 s), and SW1 is idle. */
    if ((lowPower == true) && (idleTicks >= BMS_CORE_MIN_WAIT) && (buttonUp == true))
    {
        BmsCore_WaitTicks(idleTicks);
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
    uint16_t target = (core_storageTargetMv > core_balanceFloorMv) ? core_storageTargetMv : core_balanceFloorMv;

    return (target > (uint16_t)INT16_MAX) ? INT16_MAX : (int16_t)target;
}

/**
 * @brief True when any populated cell reads above @p limitMv.
 */
static bool BmsCore_AnyCellAbove(const BmsAfe_Reading *sample, int32_t limitMv)
{
    uint8_t ch;

    for (ch = 0u; ch < BMS_AFE_CHANNELS; ch++)
    {
        if (((sample->cellMap & (1u << ch)) != 0u) && ((int32_t)sample->channelMv[ch] > limitMv))
        {
            return true;
        }
    }

    return false;
}

/**
 * @brief Leave Storage. To Standby: the chart is woken out of Sleep (SW1-like, button_time 1).
 */
static void BmsCore_LeaveStorage(bool toStandby, uint32_t tick)
{
    core_storage = false;
    core_manualStorage = false;
    core_storageBleed = false;
    core_timingStorage = false;
    core_storageDue = false;

    if ((toStandby == true) && (BmsChart_InSleep() == true))
    {
        core_wakePending = true;
        core_wakeTick = tick;
    }
}

/**
 * @brief Return true when any active AFE fault, thermistor fault, or pack fault
 *        prohibits both balancing and Storage mode (exiting Storage to Standby cleanly).
 */
static bool BmsCore_HasDisqualifyingFault(const BmsAfe_Reading *sample)
{
    uint8_t ssa = sample->safety[1];
    uint32_t afe = sample->activeAfeFaults;
    bool covLatched = ((sample->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) != 0u);

    if ((core_covRecov.recovered == true) && (covLatched == false))
    {
        ssa &= (uint8_t)~BMS_CORE_AFE_SSA_COV_BIT;
        afe &= ~(1u << 0);
    }
    if (core_cuvRecov.recovered == true)
    {
        ssa &= (uint8_t)~BMS_CORE_AFE_SSA_CUV_BIT;
        afe &= ~(1u << 1);
    }

    return (afe != 0u) || ((ssa | sample->safety[3] | sample->safety[5]) != 0u) || (core_packActiveMask != 0u) ||
           (core_swVoltActiveMask != 0u) || (core_currentActiveMask != 0u) ||
           (((core_ntcOver | core_ntcUnder) & core_ntcEnabledMask) != 0u);
}

/**
 * @brief Step the Storage state and set @p sample->storageActive (reported as state 12).
 *
 * Entry: chart in Sleep, disconnected, no SW1 wake pending, for autoStorageMinutes, with a
 * cell more than BMS_CORE_STORAGE_HYST_MV above the target; or at once by command from Standby
 * or Sleep (BmsCore_RequestStorage), connected or not and with autoStorageMinutes 0 too.
 * Exits: the stop command, SW1 held 10 s, every cell at or below the target, or automatic
 * Storage disabled while it runs (all to Standby); the chart in any
 * state but Sleep/Standby, e.g. Charge or Discharge (that state then shows). A connection
 * does not end Storage.
 *
 * @param[in,out] sample  Current reading snapshot.
 * @param[in]     tick    Current 10 ms tick.
 */
static void BmsCore_EvalStorage(BmsAfe_Reading *sample, uint32_t tick)
{
    int16_t targetMv = BmsCore_StorageTargetMv();
    uint8_t state = sample->model.batteryState;
    bool eligible;
    bool start = core_storageStart;
    bool stop = core_storageStop;

    core_storageStart = false; /* a command counts for this reading only */
    core_storageStop = false;

    if (core_storage == true)
    {
        core_manualStorage = (core_manualStorage == true) || (start == true);

        if (stop == true)
        {
            BmsCore_LeaveStorage(true, tick);
        }
        else if (sample->model.sampleValid == false)
        {
            /* no trustworthy state or cells this cycle: hold Storage, balancing is gated off */
        }
        else if (BmsCore_HasDisqualifyingFault(sample) == true)
        {
            BmsCore_LeaveStorage(true, tick);
        }
        else if ((state != BMS_CORE_CHART_SLEEP) && (state != BMS_CORE_CHART_STANDBY))
        {
            BmsCore_LeaveStorage(false, tick); /* charger or load: the chart's state shows */
        }
        else if ((core_holdSeconds >= BMS_CORE_STORAGE_EXIT_S) ||
                 ((core_storageDelayTicks == 0u) && (core_manualStorage == false)) ||
                 (BmsCore_AnyCellAbove(sample, targetMv) == false))
        {
            BmsCore_LeaveStorage(true, tick);
        }
        else
        {
            /* still draining toward the target */
        }

        sample->storageActive = core_storage;
        return;
    }

    if ((start == true) && (sample->model.sampleValid == true) &&
        ((state == BMS_CORE_CHART_STANDBY) || (state == BMS_CORE_CHART_SLEEP)) &&
        (BmsCore_HasDisqualifyingFault(sample) == false) &&
        (BmsCore_AnyCellAbove(sample, (int32_t)targetMv + BMS_CORE_STORAGE_HYST_MV) == true))
    {
        core_storage = true;
        core_manualStorage = true;
        sample->storageActive = true;
        return;
    }

    /* Automatic Storage requires delay > 0, valid model, zero active faults, SLEEP, disconnected, no SW1 wake. */
    eligible = (core_storageDelayTicks != 0u) && (sample->model.sampleValid == true) &&
               (BmsCore_HasDisqualifyingFault(sample) == false) && (state == BMS_CORE_CHART_SLEEP) &&
               (core_connected == false) && (core_wakePending == false);

    sample->storageActive = false;

    /* Reset storage timer cleanly whenever any precondition drops out. */
    if (eligible == false)
    {
        core_timingStorage = false;
        core_storageDue = false;
        return;
    }

    /* Latch Sleep start timestamp, then arm core_storageDue once autoStorageMinutes elapses. */
    if (core_timingStorage == false)
    {
        core_sleepStartedTick = tick;
        core_timingStorage = true;
    }
    else if ((tick - core_sleepStartedTick) >= core_storageDelayTicks)
    {
        core_storageDue = true;
    }

    /* Enter Storage once due if a populated cell is clearly above the target (no re-entry on noise). */
    if ((core_storageDue == true) &&
        (BmsCore_AnyCellAbove(sample, (int32_t)targetMv + BMS_CORE_STORAGE_HYST_MV) == true))
    {
        core_storage = true;
        sample->storageActive = true;
    }
}

#if BMS_PASSIVE_BALANCER_ENABLED
/**
 * @brief Exclude adjacent populated cell channels around @p bestCh per TRM 10.1 / SLUAA81.
 *
 * @param[in]     cellMap    Populated VC channel bitmask.
 * @param[in]     bestCh      Selected channel index.
 * @param[in,out] excluded  Exclusion bitmask updated with @p bestCh and its neighbors.
 */
static void BmsCore_ExcludeNeighbors(uint16_t cellMap, uint8_t bestCh, uint16_t *excluded)
{
    int16_t idx;
    uint16_t bit = (uint16_t)(1u << bestCh);

    /* Exclude selected cell itself so it is not picked twice. */
    *excluded |= bit;

    /* Walk down to find and exclude immediate populated lower neighbor (skips shorted VC13/14). */
    for (idx = (int16_t)bestCh - 1; idx >= 0; idx--)
    {
        if ((cellMap & (uint16_t)(1u << (uint8_t)idx)) != 0u)
        {
            *excluded |= (uint16_t)(1u << (uint8_t)idx);
            break;
        }
    }

    /* Walk up to find and exclude immediate populated upper neighbor. */
    for (idx = (int16_t)bestCh + 1; idx < (int16_t)BMS_AFE_CHANNELS; idx++)
    {
        if ((cellMap & (uint16_t)(1u << (uint8_t)idx)) != 0u)
        {
            *excluded |= (uint16_t)(1u << (uint8_t)idx);
            break;
        }
    }
}

/**
 * @brief Select up to @p maxCells non-adjacent populated cells above @p thresholdMv.
 *
 * Highest first (TRM 10.1 / SLUAA81: non-adjacent cells, a bounded number at once for the
 * AFE's dissipation). A cell that is bleeding now ranks BMS_CORE_BAL_HOLD_MV higher, so it
 * keeps its slot until it reaches the threshold or another cell is clearly higher: a few
 * mV of measurement noise never swaps cells (or rewrites 0x0083) from one cycle to the next.
 *
 * @param[in] sample       Current AFE reading snapshot.
 * @param[in] thresholdMv  A cell bleeds only while strictly above this voltage (mV).
 * @param[in] maxCells      Most cells bleeding at once.
 *
 * @return 16-bit VC channel bitmask for CB_ACTIVE_CELLS (0x0083).
 */
static uint16_t BmsCore_SelectPassiveMask(const BmsAfe_Reading *sample, int16_t thresholdMv, uint8_t maxCells)
{
    uint16_t mask = 0u;
    uint16_t excluded = 0u;
    uint8_t pass;

    for (pass = 0u; pass < maxCells; pass++)
    {
        int8_t bestCh = -1;
        int32_t bestRank = INT32_MIN;
        uint8_t ch;

        /* Scan only populated, unexcluded VC channels strictly above threshold. */
        for (ch = 0u; ch < BMS_AFE_CHANNELS; ch++)
        {
            uint16_t bit = (uint16_t)(1u << ch);
            bool candidate =
                ((sample->cellMap & (uint16_t)(~excluded) & bit) != 0u) && (sample->channelMv[ch] > thresholdMv);
            int32_t rank = (int32_t)sample->channelMv[ch] + (((core_balMask & bit) != 0u) ? BMS_CORE_BAL_HOLD_MV : 0);

            if ((candidate == true) && (rank > bestRank))
            {
                bestRank = rank;
                bestCh = (int8_t)ch;
            }
        }

        if (bestCh < 0)
        {
            break;
        }

        /* Add chosen channel and mask out adjacent populated channels on the next pass. */
        mask |= (uint16_t)(1u << (uint8_t)bestCh);
        BmsCore_ExcludeNeighbors(sample->cellMap, (uint8_t)bestCh, &excluded);
    }

    return mask;
}
#endif

/**
 * @brief Request a CB_ACTIVE_CELLS mask from the AFE driver and remember it (the cells that
 *        hold their slot in BmsCore_SelectPassiveMask).
 */
static void BmsCore_RequestMask(uint16_t mask)
{
    core_balMask = mask;
    BmsAfe_RequestBalance(mask);
}

/**
 * @brief Drive or inhibit the external active-balancer enable GPIO (DIO10).
 *
 * @param[in] enable  True to assert active balancer enable (only if fitted).
 */
static void BmsCore_SetActiveEnable(bool enable)
{
    /* Avoid redundant GPIO writes when enable state has not transitioned. */
    if (enable == core_activeEnabled)
    {
        return;
    }

    /* Drive external active-balancer enable only on fitted hardware variants. */
#if BMS_ACTIVE_BALANCER_FITTED
    GPIO_write(CONFIG_GPIO_CELL_EN, enable ? 1u : 0u);
#endif
    core_activeEnabled = enable;
}

/**
 * @brief End Standby levelling and release the chart's pas_bal_en (Sleep allowed again).
 */
static void BmsCore_StopLevelling(void)
{
    core_levelling = false;
    core_levelConfirm = 0u;
    core_stopConfirm = 0u;
    BmsChart_SetPassiveBalancing(false);
}

/**
 * @brief Immediately stop all active and passive cell balancing.
 */
static void BmsCore_StopBalance(void)
{
    BmsCore_SetActiveEnable(false);
    core_balStage = BMSCORE_BAL_IDLE;
    core_storageBleed = false;
    BmsCore_StopLevelling();
    BmsCore_RequestMask(0u);
}

/** @brief Count the cycles @p limit holds in a row; true once it held for 1 s. */
static bool BmsCore_Confirmed(uint8_t *count, bool limit)
{
    if (limit == false)
    {
        *count = 0u;
        return false;
    }
    if (*count < BMS_CORE_LEVEL_CONFIRM)
    {
        (*count)++;
    }
    return (*count >= BMS_CORE_LEVEL_CONFIRM);
}

/** @brief The stop limit in use: as set, at least 5 mV (measurement noise). */
static uint16_t BmsCore_StopLimit(uint16_t stopMv)
{
    return (stopMv < BMS_CORE_LEVEL_MIN_STOP_MV) ? (uint16_t)BMS_CORE_LEVEL_MIN_STOP_MV : stopMv;
}

/**
 * @brief Standby levelling only: stop at <= 10.0 or >= 60.0 degC, go on from 12.0 .. 55.0 degC,
 *        so that a sensor at a limit does not switch the balancing on and off.
 */
static bool BmsCore_BalTempOk(const BmsAfe_Reading *sample)
{
    bool out = false;
    bool back = true;
    uint8_t ch;

    for (ch = 0u; ch < BMS_AFE_NTC_COUNT; ch++)
    {
        int16_t dc = sample->ntcDc[ch];

        if ((core_ntcEnabledMask & (uint8_t)(1u << ch)) != 0u)
        {
            out = out || (dc <= BMS_CORE_BAL_MIN_TEMP_DC) || (dc >= BMS_CORE_BAL_MAX_TEMP_DC);
            back = back && (dc >= BMS_CORE_BAL_WARM_DC) && (dc <= BMS_CORE_BAL_COOL_DC);
        }
    }

    core_balTempHold = out || ((core_balTempHold == true) && (back == false));
    return (core_balTempHold == false);
}

/**
 * @brief Not safe to balance now: stop at once. One that was running is remembered, and Standby is
 *        held for up to 30 min, so that it goes on by itself once the fault or temperature is gone.
 *        Not with an undervoltage: that pack must go to Sleep.
 */
static void BmsCore_PauseBalance(uint32_t tick)
{
    if ((core_balStage != BMSCORE_BAL_IDLE) || (core_levelling == true))
    {
        core_balPaused = true;
        core_pausedActive = (core_balStage == BMSCORE_BAL_ACTIVE);
        core_balPauseTick = tick;
    }
    if (((tick - core_balPauseTick) >= BMS_CORE_BAL_PAUSE_TICKS) || (core_cuvSw.active == true) ||
        (core_packUv.active == true))
    {
        core_balPaused = false;
    }

    BmsCore_StopBalance();
    BmsChart_SetPassiveBalancing(core_balPaused);
}

/**
 * @brief Verify every configured temperature sensor (1..6) is connected, valid, fault-free,
 *        and within safe balancing thermal bounds (10.0 .. 60.0 degC).
 */
static bool BmsCore_AreNtcsSafeForBalance(const BmsAfe_Reading *sample)
{
    uint8_t mask = core_ntcEnabledMask;
    uint8_t faultMask = (uint8_t)(core_ntcOver | core_ntcUnder | core_ntcOpen | core_ntcShort);
    uint8_t ch;

    if ((mask == 0u) || ((faultMask & mask) != 0u))
    {
        return false;
    }

    for (ch = 0u; ch < BMS_AFE_NTC_COUNT; ch++)
    {
        if ((mask & (uint8_t)(1u << ch)) != 0u)
        {
            if ((sample->ntcDc[ch] <= BMS_CORE_BAL_MIN_TEMP_DC) || (sample->ntcDc[ch] >= BMS_CORE_BAL_MAX_TEMP_DC))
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
 * @param[in]  sample  Current AFE reading snapshot.
 * @param[out] minMv  Minimum populated cell voltage (mV).
 * @param[out] maxMv  Maximum populated cell voltage (mV).
 *
 * @return true if balancing conditions are safe and cell bounds are valid.
 */
static bool BmsCore_IsBalanceSafe(const BmsAfe_Reading *sample, int16_t *minMv, int16_t *maxMv)
{
    int16_t minValue = INT16_MAX;
    int16_t maxValue = 0;
    uint8_t ch;

    /* Balance only with verified AFE configuration, valid configured NTCs (1..6) within 10..60 C,
     * zero NTC faults, DIO23 not cut off, and zero active safety faults. */
    if ((sample->model.sampleValid == false) || (sample->cellMap == 0u) ||
        ((sample->configFlags & BMS_AFE_CFG_VERIFIED) == 0u) || (sample->ntcMeasured == false) ||
        (BmsCore_AreNtcsSafeForBalance(sample) == false) || (core_chargeBlocked == true) ||
        (BmsCore_HasDisqualifyingFault(sample) == true))
    {
        return false;
    }

    /* Compute min/max across populated channels and abort on open wire or a cell at the COV trip. */
    for (ch = 0u; ch < BMS_AFE_CHANNELS; ch++)
    {
        int16_t mv;

        if ((sample->cellMap & (1u << ch)) == 0u)
        {
            continue;
        }

        mv = sample->channelMv[ch];
        if ((mv <= 0) || (mv >= (int16_t)core_covTripMv))
        {
            return false;
        }

        minValue = (mv < minValue) ? mv : minValue;
        maxValue = (mv > maxValue) ? mv : maxValue;
    }

    /* Guard against empty/corrupt bounds before publishing min/max out parameters. */
    if (maxValue < minValue)
    {
        return false;
    }

    *minMv = minValue;
    *maxMv = maxValue;
    return true;
}

#if BMS_ACTIVE_BALANCER_FITTED
/**
 * @brief Staged Active -> Passive balancing (active balancer fitted). Awake in Standby only.
 *
 * @param[in] sample  Current AFE reading snapshot (safety already checked).
 * @param[in] minMv   Lowest populated cell, mV.
 * @param[in] maxMv   Highest populated cell, mV.
 */
static void BmsCore_StepStaged(const BmsAfe_Reading *sample, int16_t minMv, int16_t maxMv)
{
    uint16_t deltaMv = (uint16_t)((int32_t)maxMv - (int32_t)minMv);
    uint16_t passStop = BmsCore_StopLimit(core_passiveStopMv);
    uint16_t actStop = core_activeStopMv;
    uint16_t actStart = core_activeStartMv;
    uint16_t start = core_levelStartMv;
    uint16_t mask = 0u;
    bool up;
    bool down;

    /* Require valid monotonic thresholds and floor voltage above minimum threshold. */
    if ((minMv <= (int16_t)core_balanceFloorMv) || (core_passiveStopMv == 0u) ||
        (core_activeStartMv <= core_activeStopMv) || (core_activeStopMv <= core_passiveStopMv) ||
        (core_levelStartMv <= passStop))
    {
        core_balPaused = false;
        BmsCore_StopBalance();
        return;
    }

    /* One that a fault interrupted goes on where it was: down to its stop limit, not only from the start limit. */
    if (core_balPaused == true)
    {
        start = (uint16_t)(passStop + 1u);
        if (core_pausedActive == true)
        {
            actStart = (uint16_t)(actStop + 1u);
        }
    }

    /* Step Active (high delta, EN HIGH) -> Passive (medium delta) -> Idle (converged). Every limit must
     * hold for 1 s; between a stop and its start limit nothing changes. */
    switch (core_balStage)
    {
        case BMSCORE_BAL_ACTIVE:
            if (BmsCore_Confirmed(&core_stopConfirm, deltaMv <= actStop) == true)
            {
                core_stopConfirm = 0u;
                core_balStage = (deltaMv <= passStop) ? BMSCORE_BAL_IDLE : BMSCORE_BAL_PASSIVE;
            }
            break;

        case BMSCORE_BAL_PASSIVE:
            up = BmsCore_Confirmed(&core_levelConfirm, deltaMv >= actStart);
            down = BmsCore_Confirmed(&core_stopConfirm, deltaMv <= passStop);
            if (up == true)
            {
                /* To Active only after confirming that the passive FETs are completely off. */
                BmsCore_RequestMask(0u);
                core_balStage = (BmsAfe_PassiveOff() == true) ? BMSCORE_BAL_ACTIVE : BMSCORE_BAL_IDLE;
            }
            else if (down == true)
            {
                core_stopConfirm = 0u;
                core_balStage = BMSCORE_BAL_IDLE;
            }
            else
            {
                /* goes on */
            }
            break;

        case BMSCORE_BAL_IDLE:
        default:
            if (deltaMv < start)
            {
                core_balPaused = false; /* converged meanwhile */
            }
            if (BmsCore_Confirmed(&core_levelConfirm, (deltaMv >= start) || (deltaMv >= actStart)) == true)
            {
                if (deltaMv < actStart)
                {
                    core_balStage = BMSCORE_BAL_PASSIVE;
                }
                else
                {
                    BmsCore_RequestMask(0u);
                    if (BmsAfe_PassiveOff() == true)
                    {
                        core_balStage = BMSCORE_BAL_ACTIVE;
                    }
                }
                if (core_balStage != BMSCORE_BAL_IDLE)
                {
                    core_levelConfirm = 0u;
                    core_balPaused = false;
                }
            }
            break;
    }

    /* Drive GPIO active enable or update BQ76952 CB_ACTIVE_CELLS bitmask cleanly. */
    BmsCore_SetActiveEnable(core_balStage == BMSCORE_BAL_ACTIVE);
#if BMS_PASSIVE_BALANCER_ENABLED
    if (core_balStage == BMSCORE_BAL_PASSIVE)
    {
        /* At the stop limit the last cells go on for the 1 s that confirms it. */
        mask = (deltaMv <= passStop)
                   ? core_balMask
                   : BmsCore_SelectPassiveMask(sample, (int16_t)(minMv + (int16_t)passStop), BMS_CORE_LEVEL_MAX_CELLS);
    }
#else
    (void)sample;
#endif
    BmsChart_SetPassiveBalancing((core_balStage != BMSCORE_BAL_IDLE) || (core_balPaused == true));
    BmsCore_RequestMask(mask);
}
#endif

#if !BMS_ACTIVE_BALANCER_FITTED
/**
 * @brief Standby passive levelling (no active balancer fitted): start once the spread has been
 *        >= balStartMv for BMS_CORE_LEVEL_CONFIRM cycles, stop at <= balStopMv. Bleeds at most two
 *        non-adjacent cells more than balStopMv above the lowest cell. Called awake in Standby only.
 *
 * @param[in] sample  Current AFE reading snapshot (safety already checked).
 * @param[in] minMv   Lowest populated cell, mV.
 * @param[in] maxMv   Highest populated cell, mV.
 */
static void BmsCore_StepLevelling(const BmsAfe_Reading *sample, int16_t minMv, int16_t maxMv)
{
    uint16_t deltaMv = (uint16_t)((int32_t)maxMv - (int32_t)minMv);
    uint16_t stopMv = BmsCore_StopLimit(core_levelStopMv);
    uint16_t startMv = (core_balPaused == true) ? (uint16_t)(stopMv + 1u) : core_levelStartMv;
    uint16_t mask = 0u;

    /* Valid thresholds, and never bleed a pack whose lowest cell is at or under the floor. */
    if ((core_levelStartMv <= stopMv) || (minMv <= (int16_t)core_balanceFloorMv))
    {
        core_balPaused = false;
        BmsCore_StopLevelling();
        BmsCore_RequestMask(0u);
        return;
    }

    if (core_levelling == true)
    {
        if (BmsCore_Confirmed(&core_stopConfirm, deltaMv <= stopMv) == true)
        {
            BmsCore_StopLevelling(); /* converged */
        }
    }
    else
    {
        if (deltaMv < startMv)
        {
            core_balPaused = false; /* converged meanwhile */
        }
        if (BmsCore_Confirmed(&core_levelConfirm, deltaMv >= startMv) == true)
        {
            core_levelling = true;
            core_levelConfirm = 0u;
            core_balPaused = false;
        }
    }

#if BMS_PASSIVE_BALANCER_ENABLED
    if (core_levelling == true)
    {
        mask = (deltaMv <= stopMv)
                   ? core_balMask
                   : BmsCore_SelectPassiveMask(sample, (int16_t)(minMv + (int16_t)stopMv), BMS_CORE_LEVEL_MAX_CELLS);
    }
#else
    (void)sample;
    BmsCore_StopLevelling(); /* compiled out: never hold the chart in Standby */
#endif

    /* While levelling, the chart's pas_bal_en input keeps it in Standby (no Sleep). */
    BmsChart_SetPassiveBalancing((core_levelling == true) || (core_balPaused == true));
    BmsCore_RequestMask(mask);
}
#endif

/**
 * @brief Step Storage draining, Standby levelling, or the staged Active/Passive balancer.
 *
 * Balancing runs only awake (AFE NORMAL mode, never in AFE SLEEP): Storage keeps the board
 * awake while it has a cell to drain; Standby levelling holds the chart in Standby. Every
 * other state (Sleep, Charge, Discharge, ...) requests 0x0000.
 *
 * @param[in] sample  Current AFE reading snapshot.
 * @param[in] tick    Current 10 ms tick.
 */
static BMS_CORE_NOINLINE void BmsCore_UpdateBalanceSm(const BmsAfe_Reading *sample, uint32_t tick)
{
    int16_t minMv = 0;
    int16_t maxMv = 0;
    bool safe;

    core_balCheckedTick = tick;

    /* AFE die temperature (read every slow cycle): the bleed current heats the AFE itself. */
    if (sample->dieTempDc >= BMS_CORE_DIE_HOT_DC)
    {
        core_dieHot = true;
    }
    else if (sample->dieTempDc <= BMS_CORE_DIE_COOL_DC)
    {
        core_dieHot = false;
    }
    else
    {
        /* between 60 and 70 C: keep the last decision */
    }

    safe = (core_dieHot == false) && (BmsCore_IsBalanceSafe(sample, &minMv, &maxMv) == true);

    /* Storage: drain cells above the target. The mask is requested even in low power; the AFE
     * driver writes it only once awake, and core_storageBleed makes the core leave low power. */
    if (sample->storageActive == true)
    {
        uint16_t mask = 0u;

        BmsCore_SetActiveEnable(false);
        core_balStage = BMSCORE_BAL_IDLE;
        core_balPaused = false;
        BmsCore_StopLevelling();
#if BMS_PASSIVE_BALANCER_ENABLED
        if (safe == true)
        {
            mask = BmsCore_SelectPassiveMask(sample, BmsCore_StorageTargetMv(), BMS_CORE_STORAGE_MAX_CELLS);
        }
#endif
        core_storageBleed = (mask != 0u);
        BmsCore_RequestMask(mask);
        return;
    }

    core_storageBleed = false;

    /* Outside Storage: only awake in chart Standby, only when Standby levelling is built in. */
    if ((BMS_STANDBY_LEVELLING_ENABLED == 0) || (BmsAfe_LowPower() == true) ||
        (sample->model.batteryState != BMS_CORE_CHART_STANDBY))
    {
        core_balPaused = false; /* a charge or a load: start afresh afterwards */
        BmsCore_StopBalance();
        return;
    }

    /* ... and only when every safety gate passes. */
    if ((BmsCore_BalTempOk(sample) == false) || (safe == false))
    {
        BmsCore_PauseBalance(tick);
        return;
    }

#if !BMS_ACTIVE_BALANCER_FITTED
    BmsCore_StepLevelling(sample, minMv, maxMv);
#else
    BmsCore_StepStaged(sample, minMv, maxMv);
#endif
}

/*============================================================================*/
/*                        DIO23 CHARGE PROTECTION                             */
/*============================================================================*/

/**
 * @brief Drive DIO23 from the cut that BmsCore_CheckCharge decided (core_cutAfe) and the app's request.
 */
static void BmsCore_ApplyCharge(void)
{
    uint8_t cut = core_cutAfe;

    /* A later enable request must never undo the failed-start inhibit. */
    if (core_running == false)
    {
        cut |= BMS_CORE_CUT_STARTUP;
    }

    core_chargeBlocked = (cut != 0u);
    if (core_chargeRequested == false)
    {
        cut |= BMS_CORE_CUT_APP;
    }

    core_cutReasons = cut;
    core_chargeHigh = (cut == 0u);
    GPIO_write(CONFIG_GPIO_MOS_SW, core_chargeHigh ? 1u : 0u);
}

static void BmsCore_StepPackDebounce(BmsCore_PackDebounce_t *state, bool wantActive, uint32_t delayTicks,
                                     uint32_t tick);

/* Per-thermistor charge temperature state (core_ntcPending). */
#define BMS_CORE_NTC_OK    (0u)
#define BMS_CORE_NTC_OVER  (1u)
#define BMS_CORE_NTC_UNDER (2u)

/**
 * @brief Where one thermistor's state is heading from @p now at @p dc (a real reading).
 *
 * Trips at >= otTrip / <= utTrip; an active trip holds until <= otClear / >= utClear.
 */
static uint8_t BmsCore_NtcTarget(uint8_t now, int16_t dc)
{
    uint8_t free = (dc >= core_otTripDc)   ? BMS_CORE_NTC_OVER
                   : (dc <= core_utTripDc) ? BMS_CORE_NTC_UNDER
                                           : BMS_CORE_NTC_OK;

    if ((now == BMS_CORE_NTC_OVER) && (dc > core_otClearDc))
    {
        return BMS_CORE_NTC_OVER; /* not cooled to the recovery limit yet */
    }
    if ((now == BMS_CORE_NTC_UNDER) && (dc < core_utClearDc))
    {
        return BMS_CORE_NTC_UNDER; /* not warmed to the recovery limit yet */
    }
    return free;
}

/** @brief How long a thermistor must ask for state @p want before it leaves @p now. */
static uint32_t BmsCore_NtcDelay(uint8_t now, uint8_t want)
{
    if (want == BMS_CORE_NTC_OVER)
    {
        return core_otDetectTicks;
    }
    if (want == BMS_CORE_NTC_UNDER)
    {
        return core_utDetectTicks;
    }
    return (now == BMS_CORE_NTC_OVER) ? core_otRecoveryTicks : core_utRecoveryTicks;
}

/**
 * @brief Step the charge over/undertemperature check on all six thermistors.
 *
 * A thermistor reading open (<= -45.0 degC) or short (>= 140.0 degC) is not a temperature:
 * it is flagged and never trips or clears anything (a trip it already had holds). Every
 * other one must sit past a trip, or back inside a recovery limit, for the temperature
 * delay before its state changes. Readings that are not measured yet change nothing.
 *
 * @param[in] reading  Latest completed AFE reading snapshot.
 * @param[in] tick     Current 10 ms tick.
 */
static BMS_CORE_NOINLINE void BmsCore_StepNtc(const BmsAfe_Reading *reading, uint32_t tick)
{
    uint8_t ch;
    uint8_t open = 0u;
    uint8_t shortValue = 0u;
    uint8_t over = core_ntcOver;
    uint8_t under = core_ntcUnder;
    uintptr_t key;
    uint8_t mask;

    if (reading->ntcMeasured == false) /* AFE pins not configured and verified yet */
    {
        return;
    }

    key = HwiP_disable();
    mask = core_ntcEnabledMask;
    HwiP_restore(key);

    for (ch = 0u; ch < BMS_AFE_NTC_COUNT; ch++)
    {
        uint8_t bit = (uint8_t)(1u << ch);
        int16_t dc = reading->ntcDc[ch];
        uint8_t now = ((over & bit) != 0u)    ? BMS_CORE_NTC_OVER
                      : ((under & bit) != 0u) ? BMS_CORE_NTC_UNDER
                                              : BMS_CORE_NTC_OK;
        uint8_t want = now;

        if ((mask & bit) == 0u)
        {
            over &= (uint8_t)~bit;
            under &= (uint8_t)~bit;
            core_ntcPending[ch] = BMS_CORE_NTC_OK;
            continue;
        }

        if (dc <= BMS_AFE_NTC_OPEN_DC)
        {
            open |= bit;
        }
        else if (dc >= BMS_AFE_NTC_SHORT_DC)
        {
            shortValue |= bit;
        }
        else
        {
            want = BmsCore_NtcTarget(now, dc);
        }

        if (want == now)
        {
            core_ntcPending[ch] = now; /* nothing pending: a new excursion starts fresh */
            continue;
        }
        if (core_ntcPending[ch] != want)
        {
            core_ntcPending[ch] = want; /* start (or restart) the delay */
            core_ntcSince[ch] = tick;
        }
        if ((tick - core_ntcSince[ch]) >= BmsCore_NtcDelay(now, want))
        {
            over = (uint8_t)((over & (uint8_t)~bit) | ((want == BMS_CORE_NTC_OVER) ? bit : 0u));
            under = (uint8_t)((under & (uint8_t)~bit) | ((want == BMS_CORE_NTC_UNDER) ? bit : 0u));
        }
    }

    core_ntcOpen = open;
    core_ntcShort = shortValue;
    core_ntcOver = over;
    core_ntcUnder = under;
    /* An enabled sensor without a reading: shown, but it neither cuts the charge nor is logged. */
    BmsCore_StepPackDebounce(&core_ntcLost, (open | shortValue) != 0u, core_tempDelayTicks, tick);

    {
        uint32_t nextNtc = (((over & mask) != 0u) ? BMS_FAULT_OVERTEMP : 0u) |
                           (((under & mask) != 0u) ? BMS_FAULT_UNDERTEMP : 0u) |
                           ((core_ntcLost.active == true) ? BMS_FAULT_NTC_LOST : 0u);
        uint32_t ntcRisen = nextNtc & ~core_ntcActiveMask;
        uint32_t ntcCleared = core_ntcActiveMask & ~nextNtc;

        core_ntcActiveMask = nextNtc;
        core_packLatchedMask |= nextNtc;
        if (ntcRisen != 0u)
        {
            core_packFaultEdges |= ntcRisen;
        }
        if (ntcCleared != 0u)
        {
            core_packFaultClearEdges |= ntcCleared;
        }
    }
}

/* Keep a confirmed fault, but never count a missing observation as time at a limit. */
static void BmsCore_CancelPending(BmsCore_PackDebounce_t *state)
{
    state->pending = state->active ? 1u : 0u;
}

static void BmsCore_StepPackDebounce(BmsCore_PackDebounce_t *state, bool wantActive, uint32_t delayTicks, uint32_t tick)
{
    uint8_t want = wantActive ? 1u : 0u;
    uint8_t now = state->active ? 1u : 0u;

    if (want == now)
    {
        state->pending = now;
        return;
    }
    if (state->pending != want)
    {
        state->pending = want;
        state->sinceTick = tick;
    }
    if ((tick - state->sinceTick) >= delayTicks)
    {
        state->active = wantActive;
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
static BMS_CORE_NOINLINE void BmsCore_StepPackVolt(const BmsAfe_Reading *reading, uint32_t tick)
{
    uint32_t packMvValue = reading->packMv;
    bool wantOv;
    bool wantUv;
    uint32_t nextMask;
    uint32_t risen;
    uint32_t cleared;

    if (packMvValue < BMS_CORE_PACK_MIN_MV)
    {
        BmsCore_CancelPending(&core_packOv);
        BmsCore_CancelPending(&core_packUv);
        return;
    }

    wantOv = (core_packOv.active == true) ? (packMvValue > core_packOvClearMv) : (packMvValue >= core_packOvTripMv);
    wantUv = (core_packUv.active == true) ? (packMvValue < core_packUvClearMv) : (packMvValue <= core_packUvTripMv);

    BmsCore_StepPackDebounce(&core_packOv, wantOv, core_packOvTicks, tick);
    BmsCore_StepPackDebounce(&core_packUv, wantUv, core_packUvTicks, tick);

    nextMask = (core_packOv.active ? BMS_FAULT_PACK_OV : 0u) | (core_packUv.active ? BMS_FAULT_PACK_UV : 0u);
    risen = nextMask & ~core_packActiveMask;
    cleared = core_packActiveMask & ~nextMask;

    core_packActiveMask = nextMask;
    core_packLatchedMask |= nextMask;
    if (risen != 0u)
    {
        core_packFaultEdges |= risen;
    }
    if (cleared != 0u)
    {
        core_packFaultClearEdges |= cleared;
    }
}

static void BmsCore_StepWarnBit(uint8_t idx, bool want, uint32_t tick)
{
    BmsCore_PackDebounce_t *state = &core_warnDebounce[idx];
    uint32_t delay = state->active ? core_warnRecoveryTicks : core_warnDetectTicks;

    BmsCore_StepPackDebounce(state, want, delay, tick);
}

/**
 * @brief Evaluate early-warning thresholds (COV, CUV, OT, UT, POV, PUV) with detection & recovery debounce.
 */
static BMS_CORE_NOINLINE void BmsCore_StepWarnings(const BmsAfe_Reading *reading, uint32_t tick, bool invalidCells)
{
    uint8_t warn = 0u;
    uint8_t idx;

    if (invalidCells)
    {
        BmsCore_CancelPending(&core_warnDebounce[0u]);
        BmsCore_CancelPending(&core_warnDebounce[1u]);
    }
    if (reading->packMv < BMS_CORE_PACK_MIN_MV)
    {
        BmsCore_CancelPending(&core_warnDebounce[4u]);
        BmsCore_CancelPending(&core_warnDebounce[5u]);
    }
    if (invalidCells == false)
    {
        int16_t minMv = INT16_MAX;
        int16_t maxMv = INT16_MIN;
        bool anyCell = false;
        uint8_t ch;

        for (ch = 0u; ch < BMS_AFE_CHANNELS; ch++)
        {
            if (((reading->cellMap & (1u << ch)) != 0u) && (reading->channelMv[ch] > 0))
            {
                anyCell = true;
                if (reading->channelMv[ch] < minMv)
                {
                    minMv = reading->channelMv[ch];
                }
                if (reading->channelMv[ch] > maxMv)
                {
                    maxMv = reading->channelMv[ch];
                }
            }
        }

        if (anyCell == true)
        {
            int32_t covClear = (int32_t)core_covWarnMv - BMS_CORE_WARN_CELL_HYST_MV;
            int32_t cuvClear = (int32_t)core_cuvWarnMv + BMS_CORE_WARN_CELL_HYST_MV;
            bool wantCov =
                core_warnDebounce[0u].active ? ((int32_t)maxMv > covClear) : ((uint16_t)maxMv >= core_covWarnMv);
            bool wantCuv =
                core_warnDebounce[1u].active ? ((int32_t)minMv < cuvClear) : ((uint16_t)minMv <= core_cuvWarnMv);

            BmsCore_StepWarnBit(0u, wantCov, tick);
            BmsCore_StepWarnBit(1u, wantCuv, tick);
        }
    }

    if (reading->ntcMeasured == true)
    {
        bool anyNtc = false;
        int16_t maxDc = INT16_MIN;
        int16_t minDc = INT16_MAX;
        uint8_t ch;

        for (ch = 0u; ch < BMS_AFE_NTC_COUNT; ch++)
        {
            int16_t dc = reading->ntcDc[ch];

            if ((dc > BMS_AFE_NTC_OPEN_DC) && (dc < BMS_AFE_NTC_SHORT_DC))
            {
                anyNtc = true;
                if (dc > maxDc)
                {
                    maxDc = dc;
                }
                if (dc < minDc)
                {
                    minDc = dc;
                }
            }
        }

        if (anyNtc == true)
        {
            int32_t otClear = (int32_t)core_otWarnDc - BMS_CORE_WARN_TEMP_HYST_DC;
            int32_t utClear = (int32_t)core_utWarnDc + BMS_CORE_WARN_TEMP_HYST_DC;
            bool wantOt = core_warnDebounce[2u].active ? ((int32_t)maxDc > otClear) : (maxDc >= core_otWarnDc);
            bool wantUt = core_warnDebounce[3u].active ? ((int32_t)minDc < utClear) : (minDc <= core_utWarnDc);

            BmsCore_StepWarnBit(2u, wantOt, tick);
            BmsCore_StepWarnBit(3u, wantUt, tick);
        }
        else
        {
            BmsCore_StepWarnBit(2u, false, tick);
            BmsCore_StepWarnBit(3u, false, tick);
        }
    }

    if (reading->packMv >= BMS_CORE_PACK_MIN_MV)
    {
        uint32_t packMvValue = reading->packMv;
        uint32_t povClear =
            (core_povWarnMv > BMS_CORE_WARN_PACK_HYST_MV) ? (core_povWarnMv - BMS_CORE_WARN_PACK_HYST_MV) : 0u;
        uint32_t puvClear = core_puvWarnMv + BMS_CORE_WARN_PACK_HYST_MV;
        bool wantPov = core_warnDebounce[4u].active ? (packMvValue > povClear) : (packMvValue >= core_povWarnMv);
        bool wantPuv = core_warnDebounce[5u].active ? (packMvValue < puvClear) : (packMvValue <= core_puvWarnMv);

        BmsCore_StepWarnBit(4u, wantPov, tick);
        BmsCore_StepWarnBit(5u, wantPuv, tick);
    }

    for (idx = 0u; idx < BMS_CORE_WARN_COUNT; idx++)
    {
        if (core_warnDebounce[idx].active == true)
        {
            warn |= (uint8_t)(1u << idx);
        }
    }

    core_warnMask = warn;
}

/**
 * @brief Return min/max mV across all enabled cell channels; false if any enabled cell is missing/invalid.
 */
static bool BmsCore_ReadCellBounds(const BmsAfe_Reading *reading, bool openWire, int16_t *minMv, int16_t *maxMv)
{
    int16_t minValue = INT16_MAX;
    int16_t maxValue = INT16_MIN;
    uint8_t ch;

    if ((openWire == true) || (reading->cellMap == 0u))
    {
        return false;
    }

    for (ch = 0u; ch < BMS_AFE_CHANNELS; ch++)
    {
        if ((reading->cellMap & (uint16_t)(1u << ch)) != 0u)
        {
            int16_t mv = reading->channelMv[ch];

            if (mv <= 0)
            {
                return false;
            }
            if (mv < minValue)
            {
                minValue = mv;
            }
            if (mv > maxValue)
            {
                maxValue = mv;
            }
        }
    }

    *minMv = minValue;
    *maxMv = maxValue;
    return true;
}

/**
 * @brief Track exact 1 mV software recovery while an AFE COV/CUV bit stays held by coarse hardware hysteresis.
 */
static void BmsCore_StepVoltRecover(BmsCore_HwRecover_t *state, bool afeFault, bool cellsValid, bool atClear,
                                    bool atTrip, uint32_t tick)
{
    if ((afeFault == false) || (cellsValid == false) || (atTrip == true))
    {
        state->timing = false;
        state->recovered = false;
        return;
    }

    if (atClear == false)
    {
        state->timing = false; /* inside user hysteresis band: hold current state */
        return;
    }

    if (state->recovered == false)
    {
        if (state->timing == false)
        {
            state->timing = true;
            state->sinceTick = tick;
        }
        if ((tick - state->sinceTick) >= core_protRecoveryTicks)
        {
            state->recovered = true;
        }
    }
}

static int32_t BmsCore_ChargeMa(const BmsAfe_Reading *sample);

/**
 * @brief Current sensor check on a new CC3 reading (current build): shunt or sense wires open, shorted or loose.
 *
 *  - The reading stays at the end of the AFE's range, which no pack current reaches.
 *  - No current is read, yet the average cell moves by 150 mV within 30 min: a charge or a load the
 *    sensor does not see. After a current stops cells drift by themselves, so the comparison starts
 *    60 s later, and a rise counts only after 10 min of rest (they recover after a discharge).
 * It ends once the sensor reads real currents again, or the cells rest for a whole window.
 * It is reported and logged. It does not stop the charge: the voltage limits do not need the sensor.
 */
static BMS_CORE_NOINLINE void BmsCore_StepSensor(const BmsAfe_Reading *reading, int32_t ma, uint32_t tick)
{
    int32_t absMa = (ma < 0) ? -ma : ma;
    int32_t sumMv = 0;
    int32_t meanMv;
    int32_t moveMv;
    uint32_t zero;
    uint8_t cells = 0u;
    uint8_t ch;

    if (absMa >= BMS_CORE_SENSOR_MAX_MA)
    {
        core_sensorZero = false;
        core_sensorReal = 0u;
        if (core_sensorHigh < BMS_CORE_SENSOR_COUNT)
        {
            core_sensorHigh++;
        }
        core_sensorFault = core_sensorFault || (core_sensorHigh >= BMS_CORE_SENSOR_COUNT);
        return;
    }
    core_sensorHigh = 0u;

    if (absMa >= BMS_CORE_SENSOR_ZERO_MA)
    {
        core_sensorZero = false;
        core_sensorReal = (absMa < BMS_CORE_SENSOR_REAL_MA)           ? 0u
                          : (core_sensorReal < BMS_CORE_SENSOR_COUNT) ? (uint8_t)(core_sensorReal + 1u)
                                                                      : BMS_CORE_SENSOR_COUNT;
        if (core_sensorReal >= BMS_CORE_SENSOR_COUNT)
        {
            core_sensorFault = false;
        }
        return;
    }
    core_sensorReal = 0u;

    for (ch = 0u; ch < BMS_AFE_CHANNELS; ch++)
    {
        if ((reading->cellMap & (1u << ch)) != 0u)
        {
            if (reading->channelMv[ch] <= 0)
            {
                core_sensorZero = false; /* an open cell: no comparison */
                return;
            }
            sumMv += reading->channelMv[ch];
            cells++;
        }
    }
    if (cells == 0u)
    {
        return;
    }
    meanMv = sumMv / (int32_t)cells;

    if (core_sensorZero == false)
    {
        core_sensorZero = true;
        core_sensorBase = false;
        core_sensorZeroTick = tick;
        return;
    }
    zero = tick - core_sensorZeroTick;
    if (zero < BMS_CORE_SENSOR_SETTLE_TK)
    {
        return;
    }
    if (core_sensorBase == false)
    {
        core_sensorBase = true;
        core_sensorBaseMv = meanMv;
        core_sensorBaseTick = tick;
        return;
    }

    moveMv = meanMv - core_sensorBaseMv;
    if ((moveMv <= -BMS_CORE_SENSOR_MOVE_MV) ||
        ((moveMv >= BMS_CORE_SENSOR_MOVE_MV) &&
         ((core_sensorBaseTick - core_sensorZeroTick) >= BMS_CORE_SENSOR_REST_TK)))
    {
        core_sensorFault = true;
        core_sensorBaseMv = meanMv; /* go on from here: a rest ends the fault */
        core_sensorBaseTick = tick;
    }
    else if ((tick - core_sensorBaseTick) >= BMS_CORE_SENSOR_WINDOW_TK)
    {
        if ((moveMv <= BMS_CORE_SENSOR_STILL_MV) && (moveMv >= -BMS_CORE_SENSOR_STILL_MV))
        {
            core_sensorFault = false;
        }
        core_sensorBaseMv = meanMv;
        core_sensorBaseTick = tick;
    }
    else if (((core_sensorBaseTick - core_sensorZeroTick) < BMS_CORE_SENSOR_REST_TK) &&
             (zero >= BMS_CORE_SENSOR_REST_TK))
    {
        core_sensorBaseMv = meanMv; /* rested: from now on a rise counts too */
        core_sensorBaseTick = tick;
    }
    else
    {
        /* within the window */
    }
}

/**
 * @brief Charge and discharge overcurrent from CC3 (current build only).
 *
 * The AFE trips on its own within its delay, but only in 2 mV steps rounded up (18 A at
 * 110 uOhm, never under 4 mV): that is the fast backstop, this the exact limit. Either one
 * raises the fault. Charge overcurrent cuts DIO23 and holds it for 30 s, since the current is
 * gone the moment it is cut. Discharge overcurrent is reported; this board has no switch for it.
 */
static BMS_CORE_NOINLINE void BmsCore_StepCurrent(const BmsAfe_Reading *reading, uint32_t tick)
{
    int32_t ma = BmsCore_ChargeMa(reading);
    bool afeOcc = (reading->activeAfeFaults & BMS_FAULT_OCC) != 0u;
    bool afeOcd = (reading->activeAfeFaults & BMS_FAULT_OCD) != 0u;
    uint32_t next;
    uint32_t hold;

    if (afeOcc == true) /* the AFE has waited its own delay; the hold starts when it ends */
    {
        core_occ.active = true;
        core_occ.pending = 1u;
    }
    if (afeOcd == true)
    {
        core_ocd.active = true;
        core_ocd.pending = 1u;
    }

    if (reading->currentsCycle != core_currentCycle)
    {
        core_currentCycle = reading->currentsCycle;
        hold = (core_protRecoveryTicks > BMS_CORE_OCC_HOLD_TICKS) ? core_protRecoveryTicks : BMS_CORE_OCC_HOLD_TICKS;
        /* Active ends 10 % under the limit. */
        BmsCore_StepPackDebounce(&core_occ,
                                 afeOcc || (ma >= (core_occ.active ? ((core_occTripMa / 10) * 9) : core_occTripMa)),
                                 core_occ.active ? hold : BMS_CORE_OC_DELAY_TICKS, tick);
        BmsCore_StepPackDebounce(&core_ocd,
                                 afeOcd || (-ma >= (core_ocd.active ? ((core_ocdTripMa / 10) * 9) : core_ocdTripMa)),
                                 core_ocd.active ? core_protRecoveryTicks : BMS_CORE_OC_DELAY_TICKS, tick);
        BmsCore_StepSensor(reading, ma, tick);
    }

    next = (core_occ.active ? BMS_FAULT_OCC : 0u) | (core_ocd.active ? BMS_FAULT_OCD : 0u) |
           (core_sensorFault ? BMS_FAULT_SENSOR : 0u);
    /* What the AFE raised, it logs itself. */
    core_packFaultEdges |= next & ~(core_currentActiveMask | reading->activeAfeFaults);
    core_packFaultClearEdges |= core_currentActiveMask & ~next;
    core_packLatchedMask |= next;
    core_currentActiveMask = next;
}

/**
 * @brief The lowest cell stays at or under the shutdown voltage: ask the BLE task to switch the board off.
 *
 * Only at rest: a load pulls the cells down for a moment, and a charger is what the pack needs.
 * Never with an open wire, which reads as an empty cell, and not in the first 5 min after a start,
 * so that an empty pack can be connected and charged. That is why the AFE's own cell voltage
 * shutdown is not used: it would switch off on an open wire (TRM 7.5).
 */
static BMS_CORE_NOINLINE void BmsCore_StepShutdown(const BmsAfe_Reading *reading, bool cellsValid, int16_t minMv,
                                                   uint32_t tick)
{
    bool was = core_shutdown.active;
    bool rest = (reading->model.batteryState != BMS_CORE_CHART_CHARGE) &&
                (reading->model.batteryState != BMS_CORE_CHART_DISCHARGE);
    bool low = (core_shutdownMv != 0u) && (cellsValid == true) && (rest == true) &&
               (minMv <= (int16_t)core_shutdownMv) && ((tick >= BMS_CORE_SHUTDOWN_BOOT_TK) || (core_tickWraps != 0u));

    BmsCore_StepPackDebounce(&core_shutdown, low, BMS_CORE_SHUTDOWN_HOLD_TK, tick);
    if (core_shutdown.active != was)
    {
        core_shutdownTries = ((was == false) && (BMS_BOARD_AFE_SHUTDOWN != 0)) ? BMS_CORE_SHUTDOWN_TRIES : 0u;
    }
}

/* DIO23 follows the faults of BMS_FAULT_MASK_CHARGE_CUT. Never clear a latched OV here. */
static void BmsCore_CheckCharge(const BmsAfe_Reading *reading, uint32_t tick)
{
    bool openWire = ((reading->activeAfeFaults & BMS_FAULT_OPEN_WIRE) != 0u) || ((reading->safety[1] & 0x0Cu) == 0x0Cu);
    bool afeCovLatch = (openWire == false) && ((reading->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) != 0u);
    bool afeCov = (openWire == false) &&
                  (((reading->safety[1] & BMS_CORE_AFE_SSA_COV_BIT) != 0u) ||
                   (((reading->activeAfeFaults & BMS_CORE_AFE_FAULT_BLOCK_MASK) != 0u) && (afeCovLatch == false)));
    bool afeCuv = (openWire == false) && (((reading->safety[1] & BMS_CORE_AFE_SSA_CUV_BIT) != 0u) ||
                                          ((reading->activeAfeFaults & (1u << 1)) != 0u));
    int16_t minMv = 0;
    int16_t maxMv = 0;
    bool cellsValid = BmsCore_ReadCellBounds(reading, openWire, &minMv, &maxMv);
    /* A substituted pair mean cannot prove that each physical cell has recovered. */
    bool canRecover = cellsValid && (reading->skewMask == 0u) && (maxMv <= 5500);
    uint8_t cut = 0u; /* BMS_CORE_CUT_*: the charge faults active now */
    uint8_t start;

    BmsCore_StepVoltRecover(&core_covRecov, afeCov, canRecover, (maxMv <= (int16_t)core_covClearMv),
                            (maxMv >= (int16_t)core_covTripMv), tick);
    BmsCore_StepVoltRecover(&core_cuvRecov, afeCuv, canRecover, (minMv >= (int16_t)core_cuvClearMv),
                            (minMv <= (int16_t)core_cuvTripMv), tick);

    /* Exact 1 mV software COV/CUV fallback covers BQ76952 50.6 mV rounding & 4048 mV CUV clamp. */
    if (cellsValid == true)
    {
        bool wantCovSw = core_covSw.active ? (!canRecover || (maxMv > (int16_t)core_covClearMv))
                                           : (maxMv >= (int16_t)core_covTripMv);
        bool wantCuvSw = core_cuvSw.active ? (!canRecover || (minMv < (int16_t)core_cuvClearMv))
                                           : (minMv <= (int16_t)core_cuvTripMv);
        uint32_t nextSw;
        uint32_t risenSw;
        uint32_t clearedSw;

        BmsCore_StepPackDebounce(&core_covSw, wantCovSw,
                                 core_covSw.active ? core_protRecoveryTicks : core_covDelayTicks, tick);
        BmsCore_StepPackDebounce(&core_cuvSw, wantCuvSw,
                                 core_cuvSw.active ? core_protRecoveryTicks : core_cuvDelayTicks, tick);
        nextSw = (core_covSw.active ? (1u << 0) : 0u) | (core_cuvSw.active ? (1u << 1) : 0u);
        risenSw = nextSw & ~core_swVoltActiveMask;
        clearedSw = core_swVoltActiveMask & ~nextSw;
        core_swVoltActiveMask = nextSw;
        core_packLatchedMask |= nextSw;
        if (risenSw != 0u)
        {
            core_packFaultEdges |= risenSw;
        }
        if (clearedSw != 0u)
        {
            core_packFaultClearEdges |= clearedSw;
        }
    }
    else
    {
        BmsCore_CancelPending(&core_covSw);
        BmsCore_CancelPending(&core_cuvSw);
    }
    if (((reading->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) != 0u) || (core_covSw.active == true))
    {
        cut |= BMS_CORE_CUT_CELL_OV;
    }
    if (BMS_CURRENT_SENSING)
    {
        BmsCore_StepCurrent(reading, tick);
    }
    if (((reading->safety[1] & BMS_CORE_AFE_SSA_OCC_BIT) != 0u) || (core_occ.active == true))
    {
        cut |= BMS_CORE_CUT_OCC;
    }
    if (openWire == false)
    {
        if ((afeCov == true) && (core_covRecov.recovered == false))
        {
            cut |= BMS_CORE_CUT_CELL_OV;
        }
    }
    else
    {
        cut |= BMS_CORE_CUT_OPEN_WIRE;
    }
    BmsCore_StepNtc(reading, tick);
    cut |= (core_ntcOver != 0u) ? BMS_CORE_CUT_OVER_T : 0u;
    cut |= (core_ntcUnder != 0u) ? BMS_CORE_CUT_UNDER_T : 0u;
    BmsCore_StepPackVolt(reading, tick);
    cut |= (core_packOv.active == true) ? BMS_CORE_CUT_PACK_OV : 0u;
    BmsCore_StepWarnings(reading, tick, !cellsValid);

    /* What may start a cut now: nothing in Discharge, an open wire only in Charge. A cut then holds
     * until its fault clears, whatever the state: the cut itself ends the charge, and without the
     * hold DIO23 would go on and off for as long as the charger is there. */
    start = (reading->model.batteryState == BMS_CORE_CHART_DISCHARGE) ? 0u
            : (reading->model.batteryState == BMS_CORE_CHART_CHARGE)
                ? cut
                : (uint8_t)(cut & (uint8_t)~BMS_CORE_CUT_OPEN_WIRE);
    core_cutAfe = (uint8_t)((core_cutAfe & cut) | start);
    BmsCore_ApplyCharge();
    BmsCore_StepShutdown(reading, cellsValid, minMv, tick);
}

/**
 * @brief A BMS fault keeps the board awake, and wakes it from Sleep: the buzzer sounds only awake.
 *
 * An undervoltage does so only if a shutdown voltage is set, and until it is reached: without one
 * an empty pack would be drained further, so it may sleep as before.
 *
 * @param[in] tick  Current 10 ms tick.
 */
static void BmsCore_UpdateAwakeHold(uint32_t tick)
{
    BmsAfe_Reading *now = &core_snapshot;
    uint32_t bms;
    uint32_t afe = now->activeAfeFaults;

    if ((core_covRecov.recovered == true) && ((now->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) == 0u))
    {
        afe &= ~BMS_FAULT_CELL_OV; /* as BmsCore_Compose */
    }
    if (core_cuvRecov.recovered == true)
    {
        afe &= ~BMS_FAULT_CELL_UV;
    }
    bms = (afe | core_packActiveMask | core_ntcActiveMask | core_swVoltActiveMask | core_currentActiveMask) &
          BMS_FAULT_MASK_BMS;

    core_activeFault = (bms != 0u);
    core_awakeHold = ((bms & ~BMS_FAULT_MASK_UV) != 0u) || ((bms != 0u) && (core_shutdownMv != 0u));
    if (core_shutdown.active == true)
    {
        core_awakeHold = (core_shutdownTries != 0u); /* only until the board is off, or gave up */
    }

    BmsChart_SetAwake(core_awakeHold);
    if ((core_awakeHold == true) && (BmsChart_InSleep() == true) && (core_storage == false))
    {
        core_wakePending = true; /* next chart step sees button_time 1: Sleep -> Standby */
        core_wakeTick = tick;
    }
}

/*============================================================================*/
/*                              SWI EXECUTION                                 */
/*============================================================================*/

/**
 * @brief Pack current from the last CC3 read in mA (+ charging), 0 if none was read yet.
 */
static int32_t BmsCore_ChargeMa(const BmsAfe_Reading *sample)
{
    static const int32_t tenthMa[4] = {1, 10, 100, 1000}; /* currentUnit 1..4: 0.1, 1, 10, 100 mA */

    if ((sample->currentsCycle == 0u) || (sample->currentUnit < 1u) || (sample->currentUnit > 4u))
    {
        return 0;
    }

    return ((int32_t)sample->cc3Current * tenthMa[sample->currentUnit - 1u]) / 10;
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
 * @param[in,out] mv  The 16 channel voltages, mV.
 * @param[in]     map  Populated channels; adjacency follows this order (VC11..14 skipped on 12S, VC13/14 on 14S).
 *
 * @return The channels replaced (0 = none).
 */
static uint16_t BmsCore_CorrectSkew(int16_t *mv, uint16_t map)
{
    int16_t sorted[BMS_AFE_CHANNELS];
    uint8_t ch[BMS_AFE_CHANNELS];
    uint8_t n = 0u;
    uint8_t i;
    uint8_t j;
    int32_t median;
    uint16_t mask = 0u;

    for (i = 0u; i < BMS_AFE_CHANNELS; i++)
    {
        if ((map & (uint16_t)(1u << i)) != 0u)
        {
            int16_t v = mv[i];

            ch[n] = i;
            for (j = n; (j > 0u) && (sorted[j - 1u] > v); j--)
            {
                sorted[j] = sorted[j - 1u]; /* insertion sort for the median */
            }
            sorted[j] = v;
            n++;
        }
    }

    if (n < 3u)
    {
        return 0u;
    }

    median = ((int32_t)sorted[(n - 1u) / 2u] + (int32_t)sorted[n / 2u]) / 2;

    i = 0u;
    while (i < n)
    {
        int32_t sum = 0;
        int32_t absSum = 0;
        int32_t prev = 0;
        bool pair = false;

        for (j = i; j < n; j++)
        {
            int32_t dev = (int32_t)mv[ch[j]] - median;
            int32_t absValue = (dev < 0) ? -dev : dev;

            if (absValue < BMS_CORE_SKEW_MEMBER_MV)
            {
                break; /* the run ends at a cell near the median */
            }

            /* +E next to -E (or -E next to +E), both strong: a wire drop between them */
            pair = pair || ((j > i) && (((prev >= BMS_CORE_SKEW_STRONG_MV) && (dev <= -BMS_CORE_SKEW_STRONG_MV)) ||
                                        ((prev <= -BMS_CORE_SKEW_STRONG_MV) && (dev >= BMS_CORE_SKEW_STRONG_MV))));
            prev = dev;
            sum += dev;
            absSum += absValue;
        }

        if (j == i)
        {
            i++; /* this cell is near the median: no run here */
            continue;
        }

        if ((pair == true) && ((2 * ((sum < 0) ? -sum : sum)) <= absSum))
        {
            int32_t len = (int32_t)(j - i);
            int32_t mean = median + ((sum + ((sum < 0) ? -(len / 2) : (len / 2))) / len);
            uint8_t k;

            for (k = i; k < j; k++)
            {
                mv[ch[k]] = (int16_t)mean;
                mask |= (uint16_t)(1u << ch[k]);
            }
        }

        i = j;
    }

    return mask;
}

/**
 * @brief Apply calibrated logical per-cell trims (mV) at cell-burst completion.
 *
 * Maps logical cells 0..11 across populated cellMap bits (skipping unpopulated VC11..14
 * BMS_BOARD_CELL_MAP) before skew correction and models run.
 */
static void BmsCore_ApplyCellOffsets(BmsAfe_Reading *sample)
{
    int16_t cellOff[BMS_AFE_CHANNELS];
    uintptr_t key;
    uint8_t ch;
    uint8_t cell = 0u;

    if ((sample == NULL) || (sample->cellMap == 0u))
    {
        return;
    }

    key = HwiP_disable();
    (void)memcpy(cellOff, core_cellOffsetMv, sizeof(cellOff));
    HwiP_restore(key);

    for (ch = 0u; ch < BMS_AFE_CHANNELS; ch++)
    {
        if ((sample->cellMap & (uint16_t)(1u << ch)) == 0u)
        {
            continue;
        }

        if ((cell < BMS_AFE_CHANNELS) && (cellOff[cell] != 0) && (sample->channelMv[ch] > 0))
        {
            int32_t adj = (int32_t)sample->channelMv[ch] + (int32_t)cellOff[cell];
            if (adj < 0)
            {
                adj = 0;
            }
            else if (adj > INT16_MAX)
            {
                adj = INT16_MAX;
            }
            sample->channelMv[ch] = (int16_t)adj;
        }

        cell++;
    }
}

/**
 * @brief Apply runtime NTC enable mask and per-sensor degC trims to measured AFE thermistors.
 */
static void BmsCore_ApplyNtcConfig(BmsAfe_Reading *sample)
{
    int8_t offsetC[BMS_AFE_NTC_COUNT];
    uint8_t mask;
    uintptr_t key;
    uint8_t ch;

    if ((sample == NULL) || (sample->ntcMeasured == false))
    {
        return;
    }

    key = HwiP_disable();
    (void)memcpy(offsetC, core_ntcOffsetC, sizeof(offsetC));
    mask = core_ntcEnabledMask;
    HwiP_restore(key);

    for (ch = 0u; ch < BMS_AFE_NTC_COUNT; ch++)
    {
        int32_t dc;

        if ((mask & (uint8_t)(1u << ch)) == 0u)
        {
            sample->ntcDc[ch] = BMS_AFE_NTC_OPEN_DC;
            continue;
        }

        if ((sample->ntcDc[ch] <= BMS_AFE_NTC_OPEN_DC) || (sample->ntcDc[ch] >= BMS_AFE_NTC_SHORT_DC) ||
            (offsetC[ch] == 0))
        {
            continue;
        }

        dc = (int32_t)sample->ntcDc[ch] + ((int32_t)offsetC[ch] * 10);
        if (dc <= BMS_AFE_NTC_OPEN_DC)
        {
            dc = BMS_AFE_NTC_OPEN_DC + 1;
        }
        else if (dc >= BMS_AFE_NTC_SHORT_DC)
        {
            dc = BMS_AFE_NTC_SHORT_DC - 1;
        }
        sample->ntcDc[ch] = (int16_t)dc;
    }
}

/**
 * @brief Apply pack trim, cell stats recomputation, and NTC trims on completed cycles.
 *
 * Runs on BmsCore's private published copy (never mutating bq76952_sm's persistent afe_work
 * buffer across slow-read skips, so packMv and ntcDc never get overwritten or 10x-summed).
 */
static void BmsCore_ApplyPostCycleTrims(BmsAfe_Reading *sample)
{
    int16_t cellOff[BMS_AFE_CHANNELS];
    int16_t packOff;
    uintptr_t key;
    uint8_t ch;
    uint8_t cell = 0u;
    bool anyCellOff = false;
    int32_t maxValue = INT16_MIN;
    int32_t minValue = INT16_MAX;

    if (sample == NULL)
    {
        return;
    }

    if (sample->cellMap != 0u)
    {
        key = HwiP_disable();
        (void)memcpy(cellOff, core_cellOffsetMv, sizeof(cellOff));
        packOff = core_packOffsetMv;
        HwiP_restore(key);

        for (ch = 0u; ch < BMS_AFE_CHANNELS; ch++)
        {
            if ((sample->cellMap & (uint16_t)(1u << ch)) == 0u)
            {
                continue;
            }

            if ((cell < BMS_AFE_CHANNELS) && (cellOff[cell] != 0))
            {
                anyCellOff = true;
            }

            {
                int32_t mv = (int32_t)sample->channelMv[ch];
                maxValue = (mv > maxValue) ? mv : maxValue;
                minValue = (mv < minValue) ? mv : minValue;
            }
            cell++;
        }

        if ((anyCellOff == true) && (cell > 0u))
        {
            sample->afeMaxCellMv = (int16_t)maxValue;
            sample->afeMinCellMv = (int16_t)minValue;
        }

        if (sample->packMv >= BMS_CORE_PACK_MIN_MV)
        {
            sample->packMv = (uint32_t)((int32_t)sample->packMv + packOff);
        }
    }

    BmsCore_ApplyNtcConfig(sample);
}

/**
 * @brief Merge hardware and software fault bits with the existing recovery overrides.
 */
static uint32_t BmsCore_ActiveFaults(const BmsAfe_Reading *sample)
{
    uint32_t active = sample->activeAfeFaults;
    uint32_t activeValue = core_packActiveMask | core_ntcActiveMask | core_swVoltActiveMask | core_currentActiveMask;

    if (((sample->safety[5] & BMS_CORE_AFE_SSC_COVL_BIT) == 0u) && (core_covRecov.recovered == true) &&
        (core_covSw.active == false))
    {
        active &= ~BMS_FAULT_CELL_OV;
    }
    if ((core_cuvRecov.recovered == true) && (core_cuvSw.active == false))
    {
        active &= ~BMS_FAULT_CELL_UV;
    }
    active |= activeValue | (core_afeLost ? BMS_FAULT_AFE_LOST : 0u);
    return active;
}

static void BmsCore_Compose(BmsAfe_Reading *out)
{
    out->activeAfeFaults = BmsCore_ActiveFaults(out);
    out->latchedAfeFaults |= core_packLatchedMask;
    if ((core_tick - core_cycleTick) >= BMS_CORE_AFE_STALE_TICKS)
    {
        /* A completed cycle always stores RUN. This one is old, so report what the
         * engine does now; RUN here is only a retry between failures. */
        out->state = BmsAfe_EngineState();
        out->lastError = BmsAfe_LastError();
        if (out->state == (uint8_t)BMS_AFE_ST_RUN)
        {
            out->state = (uint8_t)BMS_AFE_ST_BACKOFF;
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
    uint32_t risen = BmsAfe_TakeFaultEdges() | core_packFaultEdges;
    uint32_t cleared = BmsAfe_TakeFaultClearEdges() | core_packFaultClearEdges;
    BmsCore_FaultEvent *ev;
    uint32_t active;

    if ((risen | cleared) == 0u)
    {
        return;
    }
    core_packFaultEdges = 0u;
    core_packFaultClearEdges = 0u;

    if (core_faultEvCount < BMS_CORE_FAULT_EVENTS)
    {
        ev = &core_faultEv[(core_faultEvHead + core_faultEvCount) % BMS_CORE_FAULT_EVENTS];
        core_faultEvCount++;
        ev->risen = 0u;
        ev->cleared = 0u;
        ev->tick = core_tick;
        ev->have = core_haveReading;
        FaultSample_Copy(&ev->reading, &core_snapshot);
        active = BmsCore_ActiveFaults(&core_snapshot);
        ev->reading.activeAfeFaults = active;
    }
    else
    {
        ev = &core_faultEv[(core_faultEvHead + core_faultEvCount - 1u) % BMS_CORE_FAULT_EVENTS];
        active = core_snapshot.activeAfeFaults | core_swVoltActiveMask | core_currentActiveMask | core_ntcActiveMask;
    }
    ev->risen |= risen;
    /* Some have two sources, the AFE and the core: cleared only once both are. */
    ev->cleared |= cleared & ~(active & (BMS_FAULT_CELL_OV | BMS_FAULT_CELL_UV | BMS_FAULT_OCC | BMS_FAULT_OCD |
                                         BMS_FAULT_OVERTEMP | BMS_FAULT_UNDERTEMP));
}

/**
 * @brief Callback invoked by the AFE engine when the 32-byte cell burst completes.
 *
 * Charger balance-lead skew is corrected first, so the models, balancing, charge checks,
 * telemetry and advertising all see the same cells (skewMask marks what was replaced).
 *
 * @param[in,out] sample  Reading being populated for this cycle.
 * @param[in]     tick    Current 10 ms tick.
 */
static void BmsCore_OnCellsReady(BmsAfe_Reading *sample, uint32_t tick)
{
    uint32_t period = BmsAfe_LowPower() ? BMS_CORE_LP_PERIOD_TICKS : BMS_CORE_PERIOD_TICKS;
    /* The AFE calls us immediately after the cell burst. CC3 is read later
     * in the script, so this is the last available calibrated value, or 0
     * before the first CC3 result. The two measurements need not be simultaneous. */
    int32_t currentMa = BmsCore_ChargeMa(sample);
    uint16_t chartButtonS = core_wakePending ? 1u : core_buttonSeconds;

    BmsCore_ApplyCellOffsets(sample);
    sample->skewMask =
        ((currentMa >= BMS_CORE_SKEW_CHARGE_MA) || (core_snapshot.model.batteryState == BMS_CORE_CHART_CHARGE))
            ? BmsCore_CorrectSkew(sample->channelMv, sample->cellMap)
            : 0u;

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
    if (core_sw1ConfirmPending == true)
    {
        if ((core_storage == true) || (core_connected == false) ||
            (core_snapshot.model.batteryState != BMS_CORE_CHART_STANDBY) ||
            ((tick - core_sw1ConfirmTick) >= BMS_CORE_SW1_CONFIRM_TIMEOUT_TK))
        {
            core_sw1ConfirmPending = false;
        }
        else if (chartButtonS < BMS_CORE_CONFIRM_HOLD_S)
        {
            chartButtonS = BMS_CORE_CONFIRM_HOLD_S;
        }
    }
#endif

    /* Follow these names to Battery_Process. No copy of the cell array.
     * Charger skew and cell trims are already applied. BLE filtering is downstream. */
    const BatteryInput input = {
        .channel_mV = sample->channelMv,
        .connectedMask = sample->cellMap,
        .packCurrent_mA = BMS_CURRENT_SENSING ? currentMa : 0,
        .nowTicks = tick,
        .periodTicks = period,
        .bleConnected = core_connected,
        .buttonHeld_s = chartButtonS
    };
    Battery_Process(&input, &sample->model);
#if (BMS_SW1_TEST_CMD_ENABLED == 1)
    if (sample->model.batteryState != BMS_CORE_CHART_STANDBY)
    {
        core_sw1ConfirmPending = false;
    }
#endif
    BmsCore_EvalStorage(sample, tick);
    core_wakePending = (core_wakePending == true) && (BmsChart_InSleep() == true);
}

/**
 * @brief Priority-0 SWI handler: advances ticks, debounces SW1, steps AFE, and updates DIO23.
 *
 * @param[in] arg0  Unused SwiP argument.
 * @param[in] arg1  Unused SwiP argument.
 */
static void BmsCore_SwiHandler(uintptr_t arg0, uintptr_t arg1)
{
    bool fastWake;
    bool lowPowerWanted;

    (void)arg0;
    (void)arg1;

    /* Advance 10 ms tick from RTC and evaluate SW1 debounce/wake state machine. */
    BmsCore_AdvanceTick();
    BmsCore_StepButtonSm(core_tick);
    fastWake = (core_wakePending == true) && ((core_tick - core_wakeTick) < BMS_CORE_WAKE_FAST_TICKS);

    /* Open seqlock odd guard before publishing any new AFE measurement snapshot. */
    core_seq++;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);

    /* Advance non-blocking BQ76952 state machine; when a full cycle finishes, update charge & balance. */
    if (BmsAfe_Step(core_tick, BmsCore_OnCellsReady) == true)
    {
        BmsCore_ApplyPostCycleTrims(&core_snapshot);
        core_haveReading = true;
        core_cycleTick = core_tick;
        core_afeLost = false;
        BmsCore_CheckCharge(&core_snapshot, core_tick);
        if ((core_storage == true) && (BmsCore_HasDisqualifyingFault(&core_snapshot) == true))
        {
            BmsCore_LeaveStorage(true, core_tick);
            core_snapshot.storageActive = false;
            core_wakePending = (core_wakePending == true) && (BmsChart_InSleep() == true);
        }
        BmsCore_UpdateAwakeHold(core_tick);
        BmsCore_UpdateBalanceSm(&core_snapshot, core_tick);

        /* Enter 2 s low-power polling only in chart Sleep with BLE disconnected, no recent wake,
         * and no Storage drain running (cells are balanced only while awake). */
        lowPowerWanted = (BmsChart_InSleep() == true) && (core_connected == false) && (fastWake == false) &&
                         (core_storageBleed == false) && (core_awakeHold == false);
        if (lowPowerWanted != core_lowPowerWanted)
        {
            core_lowPowerWanted = lowPowerWanted;
            BmsAfe_SetLowPower(lowPowerWanted);
        }
    }

    /* Immediately exit low power if BLE connected or SW1 triggered a wake burst. */
    if (((core_connected == true) || (fastWake == true)) && (core_lowPowerWanted == true))
    {
        core_lowPowerWanted = false;
        BmsAfe_SetLowPower(false);
    }

    /* A lost AFE is a peripheral fault: shown, not logged, and DIO23 stays as it was. */
    if ((core_tick - core_cycleTick) >= BMS_CORE_AFE_LOST_TICKS)
    {
        core_afeLost = true;
        core_packLatchedMask |= BMS_FAULT_AFE_LOST;
    }

    /* Failsafe: turn off active balancer if AFE readings stop arriving for > 3 cycles. */
    if ((core_activeEnabled == true) && ((core_tick - core_balCheckedTick) > (3u * BMS_CORE_PERIOD_TICKS)))
    {
        BmsCore_StopBalance();
    }

    BmsCore_FreezeFaults();

    /* Reprogram ClockP for next 10 ms tick or deep one-shot standby wait. */
    BmsCore_PlanClock();

    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    core_seq++;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Initialize GPIOs, open the AFE driver, and start the 10 ms RTC-backed ClockP tick.
 */
bool BmsCore_Start(const BmsThresholds *thresholds)
{
    SwiP_Params swiParams;
    ClockP_Params clockParams;
    uint32_t tickUs;
    uint32_t periodValue;

    /* Guard against repeated initialization after startup. */
    if (core_running == true)
    {
        return true;
    }

    /* The stored charge temperature and pack-voltage windows apply from the first reading. */
    if (thresholds != NULL)
    {
        BmsCore_SetTempLimits(thresholds);
        BmsCore_SetPackLimits(thresholds);
    }

    /* Derive integer ClockP ticks per 10 ms core tick from DPL timer resolution. */
    tickUs = ClockP_getSystemTickPeriod();
    if ((tickUs == 0u) || ((BMS_CORE_TICK_US % tickUs) != 0u))
    {
        BmsCore_ApplyCharge();
        return false;
    }

    periodValue = BMS_CORE_TICK_US / tickUs;
    core_clockPeriod = periodValue;
    core_startTicks = ClockP_getSystemTicks64();

    /* Construct priority-0 BMS SWI where AFE, DIO23 protection, models, and balancing execute. */
    SwiP_Params_init(&swiParams);
    swiParams.priority = BMS_CORE_SWI_PRIORITY;

    if (SwiP_construct(&core_swi, BmsCore_SwiHandler, &swiParams) == NULL)
    {
        BmsCore_ApplyCharge();
        return false;
    }

    /* Construct RTC-backed ClockP timer (initially stopped until GPIOs/AFE open). */
    ClockP_Params_init(&clockParams);
    clockParams.period = periodValue;
    clockParams.startFlag = false;

    if (ClockP_construct(&core_clock, BmsCore_ClockIsr, periodValue, &clockParams) == NULL)
    {
        SwiP_destruct(&core_swi);
        BmsCore_ApplyCharge();
        return false;
    }

    /* Configure active balancer pin (if fitted) and preserve SysConfig ALERT settings for parking. */
#if BMS_ACTIVE_BALANCER_FITTED
    GPIO_setConfig(CONFIG_GPIO_CELL_EN, GPIO_CFG_OUTPUT | GPIO_CFG_OUT_LOW);
#endif
    GPIO_getConfig(CONFIG_GPIO_ALERT_IN, &core_alertConfig);
    GPIO_setCallback(CONFIG_GPIO_ALERT_IN, BmsCore_AlertEdgeIsr);
    GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
    GPIO_enableInt(CONFIG_GPIO_ALERT_IN);

    /* Enable falling-edge SW1 interrupt to wake MCU from standby immediately on button press. */
    GPIO_setCallback(CONFIG_GPIO_PUSH_IN, BmsCore_ButtonEdgeIsr);
    GPIO_clearInt(CONFIG_GPIO_PUSH_IN);
    GPIO_enableInt(CONFIG_GPIO_PUSH_IN);

    /* Register SWI wake callback, sync NTC mask, open BQ76952 engine with thresholds, and start 10 ms tick. */
    BmsAfe_SetNtcMask(core_ntcEnabledMask);
    BmsAfe_SetWakeFn(BmsCore_WakeSwi);
    (void)BmsAfe_Open(CONFIG_I2C_BMS, thresholds, &core_snapshot);

    core_cycleTick = core_tick; /* the first cycle has the same time limit */
    ClockP_start(ClockP_handle(&core_clock));
    core_running = true;
    BmsCore_ApplyCharge();
    return true;
}

/**
 * @brief Configure Standby passive levelling spread thresholds in millivolts.
 */
void BmsCore_SetLevelling(uint16_t startMv, uint16_t stopMv)
{
    /* Stop any levelling atomically before replacing its limits; it restarts on the new ones. */
    uintptr_t key = HwiP_disable();

    BmsCore_StopBalance();
    core_levelStartMv = startMv;
    core_levelStopMv = stopMv;
    HwiP_restore(key);
}

/**
 * @brief Configure staged active/passive balancing delta thresholds in millivolts.
 */
void BmsCore_SetBalanceThresholds(uint8_t activeStartMv, uint8_t activeStopMv, uint8_t passiveStopMv)
{
    /* Stop ongoing balancing atomically with IRQs off before replacing staged delta limits. */
    uintptr_t key = HwiP_disable();

    BmsCore_StopBalance();
    core_activeStartMv = activeStartMv;
    core_activeStopMv = activeStopMv;
    core_passiveStopMv = passiveStopMv;
    HwiP_restore(key);
}

/**
 * @brief Configure automatic Storage mode delay and passive bleed voltage limits.
 */
void BmsCore_SetStorage(uint32_t minutes, uint16_t targetMv, uint16_t floorMv)
{
    /* Clamp delay minutes so conversion to 10 ms ticks cannot overflow uint32_t. */
    uint32_t maxMin = UINT32_MAX / BMS_CORE_TICKS_PER_MIN;
    uint32_t safeMin = (minutes > maxMin) ? maxMin : minutes;
    uintptr_t key = HwiP_disable();

    /* Reset pending storage timer whenever user commits new delay or target voltages. */
    core_storageDelayTicks = safeMin * BMS_CORE_TICKS_PER_MIN;
    core_storageTargetMv = targetMv;
    core_balanceFloorMv = floorMv;
    core_timingStorage = false;
    core_storageDue = false;
    HwiP_restore(key);
}

/**
 * @brief Store per-cell and pack voltage trims atomically for application in SWI cycles.
 */
void BmsCore_SetVoltageOffsets(const int16_t *cellOffsetsMv, uint8_t count, int16_t packOffsetMv)
{
    uint8_t copy = (count <= BMS_AFE_CHANNELS) ? count : BMS_AFE_CHANNELS;
    uintptr_t key = HwiP_disable();
    uint8_t i;

    for (i = 0u; i < copy; i++)
    {
        core_cellOffsetMv[i] = (cellOffsetsMv != NULL) ? cellOffsetsMv[i] : 0;
    }
    for (; i < BMS_AFE_CHANNELS; i++)
    {
        core_cellOffsetMv[i] = 0;
    }
    core_packOffsetMv = packOffsetMv;
    HwiP_restore(key);
}

/**
 * @brief Store per-thermistor offsets and enable mask atomically for SWI application.
 */
void BmsCore_SetNtcConfig(const int8_t *offsetC, uint8_t count, uint8_t enabledMask)
{
    uint8_t copy = (count <= BMS_AFE_NTC_COUNT) ? count : BMS_AFE_NTC_COUNT;
    uintptr_t key = HwiP_disable();
    uint8_t i;

    for (i = 0u; i < copy; i++)
    {
        core_ntcOffsetC[i] = (offsetC != NULL) ? offsetC[i] : 0;
    }
    for (; i < BMS_AFE_NTC_COUNT; i++)
    {
        core_ntcOffsetC[i] = 0;
    }
    core_ntcEnabledMask = (uint8_t)(enabledMask & BMS_AFE_NTC_ALL_MASK);
    HwiP_restore(key);
    BmsAfe_SetNtcMask(core_ntcEnabledMask);
}

/**
 * @brief Set manual BLE charge-enable request (DIO23 remains gated by active faults).
 */
void BmsCore_RequestCharge(bool allow)
{
    uintptr_t key = HwiP_disable();

    core_chargeRequested = allow;

    BmsCore_ApplyCharge();
    HwiP_restore(key);
}

/**
 * @brief Read current commanded DIO23 charge MOSFET level.
 */
bool BmsCore_ChargeHigh(void)
{
    return core_chargeHigh;
}

/**
 * @brief Read the DIO23 cut-off causes and the per-thermistor open/short/OT/UT state.
 */
void BmsCore_GetChargeStatus(BmsCore_ChargeStatus *status)
{
    uintptr_t key;

    if (status == NULL)
    {
        return;
    }

    key = HwiP_disable(); /* one consistent SWI cycle */
    status->cutReasons = core_cutReasons;
    status->openMask = core_ntcOpen;
    status->shortMask = core_ntcShort;
    status->overMask = core_ntcOver;
    status->underMask = core_ntcUnder;
    HwiP_restore(key);
}

/**
 * @brief Set the charge temperature window every thermistor is held to, with its times.
 */
void BmsCore_SetTempLimits(const BmsThresholds *thresholds)
{
    uintptr_t key;

    if (thresholds == NULL)
    {
        return;
    }

    key = HwiP_disable(); /* the SWI never sees half a window */
    core_otTripDc = thresholds->otTripDc;
    core_otClearDc = thresholds->otClearDc;
    core_utTripDc = thresholds->utTripDc;
    core_utClearDc = thresholds->utClearDc;
    core_otDetectTicks = (uint32_t)thresholds->otDetectS * BMS_CORE_TICKS_PER_SEC;
    core_otRecoveryTicks = (uint32_t)thresholds->otRecoveryS * BMS_CORE_TICKS_PER_SEC;
    core_utDetectTicks = (uint32_t)thresholds->utDetectS * BMS_CORE_TICKS_PER_SEC;
    core_utRecoveryTicks = (uint32_t)thresholds->utRecoveryS * BMS_CORE_TICKS_PER_SEC;
    HwiP_restore(key);
}

/**
 * @brief Set how long a thermistor must read open or shorted (and valid again).
 */
void BmsCore_SetTempDelay(uint16_t delayMs)
{
    uintptr_t key = HwiP_disable();

    core_tempDelayTicks = (uint32_t)delayMs / BMS_CORE_TICK_MS;
    HwiP_restore(key);
}

/**
 * @brief Set software COV/CUV recovery debounce delay (config protRecoveryMs).
 */
void BmsCore_SetRecoveryDelay(uint16_t delayMs)
{
    uintptr_t key = HwiP_disable();

    core_protRecoveryTicks = ((uint32_t)delayMs + BMS_CORE_TICK_MS - 1u) / BMS_CORE_TICK_MS;
    BmsCore_CancelPending(&core_covSw);
    BmsCore_CancelPending(&core_cuvSw);
    core_covRecov.timing = false;
    core_cuvRecov.timing = false;
    HwiP_restore(key);
}

/**
 * @brief Configure firmware cell, pack and current protection limits and delays.
 */
void BmsCore_SetPackLimits(const BmsThresholds *thresholds)
{
    uintptr_t key;

    if (thresholds == NULL)
    {
        return;
    }

    key = HwiP_disable();
    core_covTripMv = thresholds->covTripMv;
    core_covClearMv = thresholds->covClearMv;
    core_cuvTripMv = thresholds->cuvTripMv;
    core_cuvClearMv = thresholds->cuvClearMv;
    core_covRecov.timing = false;
    core_covRecov.recovered = false;
    core_cuvRecov.timing = false;
    core_cuvRecov.recovered = false;
    core_packOvTripMv = (uint32_t)thresholds->packOvTrip10mV * 10u;
    core_packOvClearMv = (uint32_t)thresholds->packOvClear10mV * 10u;
    core_packUvTripMv = (uint32_t)thresholds->packUvTrip10mV * 10u;
    core_packUvClearMv = (uint32_t)thresholds->packUvClear10mV * 10u;
    core_packOvTicks = (uint32_t)thresholds->packOvDelayMs / BMS_CORE_TICK_MS;
    core_packUvTicks = (uint32_t)thresholds->packUvDelayMs / BMS_CORE_TICK_MS;
    core_shutdownMv = thresholds->shutdownMv;
    core_occTripMa = (int32_t)thresholds->occTrip10mA * 10;
    core_ocdTripMa = (int32_t)thresholds->ocd1Trip10mA * 10;
    core_covDelayTicks = (uint32_t)thresholds->covDelayMs / BMS_CORE_TICK_MS;
    core_cuvDelayTicks = (uint32_t)thresholds->cuvDelayMs / BMS_CORE_TICK_MS;
    BmsCore_CancelPending(&core_covSw);
    BmsCore_CancelPending(&core_cuvSw);
    BmsCore_CancelPending(&core_packOv);
    BmsCore_CancelPending(&core_packUv);
    HwiP_restore(key);
}

/**
 * @brief Configure runtime early-warning limits from BmsConfig.
 */
void BmsCore_SetWarnLimits(uint16_t covWarnMv, uint16_t cuvWarnMv, int16_t otWarnDc, int16_t utWarnDc,
                           uint16_t povWarn10mV, uint16_t puvWarn10mV, uint16_t detectMs, uint16_t recoveryMs)
{
    uintptr_t key = HwiP_disable();
    uint8_t idx;

    core_covWarnMv = covWarnMv;
    core_cuvWarnMv = cuvWarnMv;
    core_otWarnDc = otWarnDc;
    core_utWarnDc = utWarnDc;
    core_povWarnMv = (uint32_t)povWarn10mV * 10u;
    core_puvWarnMv = (uint32_t)puvWarn10mV * 10u;
    core_warnDetectTicks = (uint32_t)detectMs / BMS_CORE_TICK_MS;
    core_warnRecoveryTicks = (uint32_t)recoveryMs / BMS_CORE_TICK_MS;
    for (idx = 0u; idx < BMS_CORE_WARN_COUNT; idx++)
    {
        core_warnDebounce[idx].pending = core_warnDebounce[idx].active ? 1u : 0u;
    }
    HwiP_restore(key);
}

/**
 * @brief Return true while a BMS fault (BMS_FAULT_MASK_BMS) is active: fault buzzer.
 */
bool BmsCore_HasActiveFault(void)
{
    return core_activeFault;
}

/**
 * @brief Return active early-warning bitmask (BMS_CORE_WARN_*).
 */
uint8_t BmsCore_WarningMask(void)
{
    return core_warnMask;
}

bool BmsCore_ButtonFlag(void)
{
    uintptr_t key = HwiP_disable();
    bool flag = (core_pressSeen == true) &&
                (((core_tick - core_pressTick) < (BMS_CORE_BUTTON_FLAG_MS / BMS_CORE_TICK_MS)) ||
                 (core_btnState == BMSCORE_BTN_WAKE_HOLD) || (core_btnState == BMSCORE_BTN_DISPLAY_HOLD));

    core_pressSeen = flag; /* the tick may wrap before the next press */
    HwiP_restore(key);
    return flag;
}

bool BmsCore_TakeShutdown(void)
{
    uintptr_t key = HwiP_disable();
    bool due = (core_shutdownTries != 0u);

    if (due == true)
    {
        core_shutdownTries--;
    }
    HwiP_restore(key);
    return due;
}

const BmsCore_FaultEvent *BmsCore_PeekFaultEvent(uint32_t *ageS)
{
    const BmsCore_FaultEvent *event;
    uintptr_t key;

    if (core_faultEvCount == 0u) /* one byte, and only this task lowers it */
    {
        return NULL;
    }
    event = &core_faultEv[core_faultEvHead]; /* the SWI writes only to slots behind it */
    key = HwiP_disable();
    *ageS = (core_tick - event->tick) / BMS_CORE_TICKS_PER_SEC;
    HwiP_restore(key);
    return event;
}

void BmsCore_ReleaseFaultEvent(void)
{
    uintptr_t key = HwiP_disable();

    if (core_faultEvCount != 0u)
    {
        core_faultEvHead = (uint8_t)((core_faultEvHead + 1u) % BMS_CORE_FAULT_EVENTS);
        core_faultEvCount--;
    }
    HwiP_restore(key);
}

/**
 * @brief Copy the latest completed AFE reading snapshot using a lock-free seqlock.
 */
bool BmsCore_GetReading(BmsAfe_Reading *out)
{
    uint32_t before;
    uint8_t try;

    /* Reject null buffer or requests before the first AFE cycle publishes. */
    if ((out == NULL) || (core_haveReading == false))
    {
        return false;
    }

    /* Lock-free seqlock retry: copy snapshot only while SWI is not mutating it (even seq). */
    for (try = 0u; try < BMS_CORE_READ_TRIES; try++)
    {
        before = core_seq;
        if ((before & 1u) != 0u)
        {
            continue;
        }

        __atomic_signal_fence(__ATOMIC_SEQ_CST);
        *out = core_snapshot;
        BmsCore_Compose(out);
        __atomic_signal_fence(__ATOMIC_SEQ_CST);

        /* Succeed only if SWI did not start another write mid-copy. */
        if (core_seq == before)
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
    return core_running;
}

/**
 * @brief Return saturating MCU uptime in whole seconds from the 64-bit ClockP tick.
 */
uint32_t BmsCore_UptimeSeconds(void)
{
    uint8_t wraps;
    uint32_t ticks;

    /* Sample wrap byte + 32-bit tick coherently across potential SWI updates. */
    do
    {
        wraps = core_tickWraps;
        ticks = core_tick;
    } while (wraps != core_tickWraps);

    /* Saturate cleanly at UINT32_MAX after ~136 years instead of wrapping seconds. */
    if (wraps >= 100u)
    {
        return UINT32_MAX;
    }

    return (uint32_t)((((uint64_t)wraps << 32) | ticks) / BMS_CORE_TICKS_PER_SEC);
}

/**
 * @brief Return MCU uptime in milliseconds (10 ms resolution, wraps at 49.7 days).
 */
uint32_t BmsCore_UptimeMs(void)
{
    return core_tick * BMS_CORE_TICK_MS;
}

/**
 * @brief Service task-context AFE operations (reopening wedged I2C driver) safely.
 */
void BmsCore_ServiceFromTask(void)
{
    if (BmsAfe_NeedsRecovery() == true)
    {
        BmsAfe_Recover();
        SwiP_post(&core_swi);
    }
}

/**
 * @brief Publish BLE connection state to the core acquisition engine.
 */
void BmsCore_SetConnected(bool connected)
{
    core_connected = connected;
    SwiP_post(&core_swi);
}

/**
 * @brief Check whether the acquisition engine is currently running in low-power mode (one reading every 2 s).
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
    return core_waits;
}

/**
 * @brief Return saturating count of falling ALERT edges observed while awake.
 */
uint32_t BmsCore_AlertEdges(void)
{
    return core_alertEdges;
}

/**
 * @brief Return the current debounced SW1 hold duration in whole seconds.
 */
uint16_t BmsCore_ButtonSeconds(void)
{
    return core_buttonSeconds;
}

/**
 * @brief Return total debounced display button presses since boot (excluding Sleep wakes).
 */
uint32_t BmsCore_ButtonPresses(uint32_t *lastPressMs)
{
    /* Disable IRQs briefly so press count and timestamp match atomically against SWI. */
    uintptr_t key = HwiP_disable();
    uint32_t presses = core_buttonPresses;

    if (lastPressMs != NULL)
    {
        *lastPressMs = core_displayPressMs;
    }

    HwiP_restore(key);
    return presses;
}

uint16_t BmsCore_BalanceMask(void)
{
    uintptr_t key = HwiP_disable();
    uint16_t mask = core_balMask;

    HwiP_restore(key);
    return mask;
}

uint16_t BmsCore_StorageTarget(void)
{
    return (uint16_t)BmsCore_StorageTargetMv();
}

BmsCore_StorageAnswer BmsCore_RequestStorage(bool enter)
{
    BmsCore_StorageAnswer answer = BMS_CORE_STORAGE_OK;
    const BmsAfe_Reading *now = &core_snapshot;
    int16_t minValue;
    int16_t maxValue;
    uintptr_t key;

    if ((core_running == false) || (core_haveReading == false))
    {
        return BMS_CORE_STORAGE_NOT_IDLE;
    }

    key = HwiP_disable();

    if (enter == false)
    {
        core_storageStart = false;
        core_storageStop = true;
    }
    else if (core_storage == true)
    {
        core_storageStop = false;
        core_storageStart = true; /* already running: now it no longer depends on the timer */
    }
    else if ((now->model.sampleValid == false) || (now->model.ready == 0u) ||
             ((now->model.batteryState != BMS_CORE_CHART_STANDBY) && (now->model.batteryState != BMS_CORE_CHART_SLEEP)))
    {
        answer = BMS_CORE_STORAGE_NOT_IDLE;
    }
    else if (BmsCore_HasDisqualifyingFault(now) == true)
    {
        answer = BMS_CORE_STORAGE_FAULT;
    }
    else if (BmsCore_AnyCellAbove(now, (int32_t)BmsCore_StorageTargetMv() + BMS_CORE_STORAGE_HYST_MV) == false)
    {
        answer = BMS_CORE_STORAGE_AT_TARGET;
    }
    else if ((BMS_PASSIVE_BALANCER_ENABLED == 0) || (core_dieHot == true) ||
             (BmsCore_IsBalanceSafe(now, &minValue, &maxValue) == false))
    {
        answer = BMS_CORE_STORAGE_BLOCKED;
    }
    else
    {
        core_storageStop = false;
        core_storageStart = true;
    }

    HwiP_restore(key);

    return answer;
}

uint8_t BmsCore_NtcEnabledMask(void)
{
    uintptr_t key = HwiP_disable();
    uint8_t mask = core_ntcEnabledMask;

    HwiP_restore(key);
    return mask;
}

uint8_t BmsCore_ConfigWindowState(void)
{
    uintptr_t key;
    uint8_t state;
    bool ok;

    if ((core_running == false) || (core_haveReading == false))
    {
        return 0u;
    }

    key = HwiP_disable();
    ok = (core_snapshot.model.sampleValid == true) && (core_snapshot.model.ready != 0u) &&
         (core_snapshot.storageActive == false);
    state = core_snapshot.model.batteryState;
    HwiP_restore(key);

    if (ok == false)
    {
        return 0u;
    }

    return (state == BMS_CORE_CHART_STANDBY) ? 1u : ((state == 5u) ? 2u : 0u);
}

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
bool BmsCore_TriggerSw1Confirm(void)
{
    uintptr_t key;
    bool ok = false;

    if ((core_running == false) || (core_haveReading == false))
    {
        return false;
    }

    key = HwiP_disable();
    if ((core_storage == false) && (core_connected == true) && (core_snapshot.model.sampleValid == true) &&
        (core_snapshot.model.batteryState == BMS_CORE_CHART_STANDBY))
    {
        core_sw1ConfirmTick = core_tick;
        core_sw1ConfirmPending = true;
        ok = true;
    }
    HwiP_restore(key);

    if (ok == true)
    {
        SwiP_post(&core_swi);
    }

    return ok;
}
#endif
