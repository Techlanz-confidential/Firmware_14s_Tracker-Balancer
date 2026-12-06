/**
 * @file  bms_core.c
 * @brief Real-time BMS core: 10 ms RTC-backed ClockP tick, SW1/ALERT handling,
 *        DIO23 charge protection state machine, and Storage/Passive balancing.
 *
 * Non-blocking state machines run in a priority-0 SwiP. DIO23 (CONFIG_GPIO_MOS_SW)
 * starts High to allow charging and is driven Low on cell overvoltage (>= 4250 mV,
 * recovers <= 4210 mV), TS1 overtemperature (>= 60.0 C, recovers <= 50.0 C), TS1
 * undertemperature (<= 10.0 C, recovers >= 20.0 C), or AFE charge overcurrent.
 * Passive cell balancing follows BQ76952 TRM Section 10.1 and TI SLUAA81: at most
 * two non-adjacent populated cells bleed simultaneously and stop immediately on
 * faults, temperature violations, or overvoltage.
 */
#include "bms_core.h"

#include <stddef.h>
#include <string.h>

#include <ti/drivers/GPIO.h>
#include <ti/drivers/dpl/ClockP.h>
#include <ti/drivers/dpl/HwiP.h>
#include <ti/drivers/dpl/SwiP.h>
#include "ti_drivers_config.h"
#include "6_SOC_Indicator/bms_features.h"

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

#define BMS_CORE_OV_TRIP_MV       (4250)
#define BMS_CORE_OV_RECOVER_MV    (4210)
#define BMS_CORE_TS1_MIN_VALID_DC (-450)
#define BMS_CORE_TS1_MAX_VALID_DC (1400)
#define BMS_CORE_OTC_TRIP_DC      (600)
#define BMS_CORE_OTC_RECOVER_DC   (500)
#define BMS_CORE_UTC_TRIP_DC      (100)
#define BMS_CORE_UTC_RECOVER_DC   (200)
#define BMS_CORE_AFE_SSA_COV_BIT     (0x08u)
#define BMS_CORE_AFE_SSA_OCC_BIT     (0x10u)
#define BMS_CORE_AFE_SSB_CHARGE_MASK (0xD5u) /* UTC | UTINT | OTC | OTINT | OTF (exclude OTD/UTD) */
#define BMS_CORE_AFE_SSC_CHARGE_MASK (0x16u) /* HWDF | PTOS | COVL (exclude OCDL/SCDL/OCD3)    */
#define BMS_CORE_AFE_FAULT_BLOCK_MASK \
    ((1u << 0) | (1u << BMS_AFE_FAULT_OCC_BIT) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | \
     (1u << 13) | (1u << 28))
#define BMS_CORE_OPEN_WIRE_CYCLES    (3u)
#define BMS_CORE_OC_TRIP_CYCLES      (10u)   /* 1.0 s awake debounce for SW OCC/OCD                */
#define BMS_CORE_OC_CLEAR_CYCLES     (20u)   /* 2.0 s awake hysteresis recovery at <= 90% limit    */
#define BMS_CORE_DEFAULT_CHG_MAX_MA  (35000u)
#define BMS_CORE_DEFAULT_DIS_MAX_MA  (110000u)
#define BMS_CORE_STALE_TICKS         (300u)

#define BMS_CORE_BAL_MIN_TEMP_DC  (100)
#define BMS_CORE_BAL_MAX_TEMP_DC  (600)
#define BMS_CORE_BAL_MAX_CELL_MV  (4250)
#define BMS_CORE_MAX_PASSIVE_CELLS (2u)

#define BMS_CORE_CHART_STANDBY    (0u)
#define BMS_CORE_CHART_SLEEP      (11u)
#define BMS_CORE_CHART_STORAGE    (12u)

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
static bool                   BmsCore_bRawPressed;
static bool                   BmsCore_bWakePending;
static volatile bool          BmsCore_bAlertWakeIrq;

/* Seqlock snapshot protection. */
static volatile uint32_t      BmsCore_u32Seq;
static volatile bool          BmsCore_bHaveReading;
static uint32_t               BmsCore_u32LastReadingTick;

/* DIO23 charge cutoff state (starts High at boot per SysConfig). */
static bool                   BmsCore_bChargeBlocked;
static bool                   BmsCore_bChargeRequested = true;
static volatile bool          BmsCore_bChargeHigh      = true;
static bool                   BmsCore_bFaultOv;
static bool                   BmsCore_bFaultHot;
static bool                   BmsCore_bFaultCold;
static bool                   BmsCore_bFaultOpenWire;
static uint8_t                BmsCore_u8OpenWireStreak;
static bool                   BmsCore_bFaultOcc;
static bool                   BmsCore_bFaultOcd;
static uint8_t                BmsCore_u8OccTripStreak;
static uint8_t                BmsCore_u8OccClearStreak;
static uint8_t                BmsCore_u8OcdTripStreak;
static uint8_t                BmsCore_u8OcdClearStreak;
static uint32_t               BmsCore_u32MaxChargeMa     = BMS_CORE_DEFAULT_CHG_MAX_MA;
static uint32_t               BmsCore_u32MaxDischargeMa  = BMS_CORE_DEFAULT_DIS_MAX_MA;
static uint32_t               BmsCore_u32SwFaults;
static uint32_t               BmsCore_u32SwLatchedFaults;
static bool                   BmsCore_bFaultAfeHw;
static bool                   BmsCore_bFaultAfeComm;

/* Storage and cell-balancing state machine variables. */
static uint32_t               BmsCore_u32StorageDelayTicks;
static uint32_t               BmsCore_u32SleepStartedTick;
static uint16_t               BmsCore_u16StorageTargetMv;
static uint16_t               BmsCore_u16BalanceFloorMv;
static bool                   BmsCore_bTimingStorage;
static bool                   BmsCore_bStorageDue;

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

    /* Wake immediately from 2 s low-power standby on BQ76952 SRP/SRN Wake Comparator or fault ALERT. */
    if (BmsAfe_LowPower() == true)
    {
        GPIO_disableInt(CONFIG_GPIO_ALERT_IN);
        BmsCore_bAlertWakeIrq = true;
        BmsAfe_WakeNow();
        SwiP_post(&BmsCore_stSwi);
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
 * @brief Advance the SW1 debounce and wake/display state machine each 10 ms tick.
 *
 * @param[in] u32Tick  Current 10 ms tick count.
 */
static void BmsCore_StepButtonSm(uint32_t u32Tick)
{
    /* Sample active-low SW1 GPIO and restart debounce timer whenever pin state toggles. */
    bool bPressed = (GPIO_read(CONFIG_GPIO_PUSH_IN) == 0u);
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
                BmsCore_eBtnState = BMSCORE_BTN_IDLE;
            }
            break;

        case BMSCORE_BTN_DISPLAY_HOLD:
        default:
            /* Clear hold counter on release; otherwise expose elapsed whole seconds for config/cycle reset. */
            if ((bPressed == false) && (bStable == true))
            {
                BmsCore_u16ButtonSeconds = 0u;
                BmsCore_eBtnState = BMSCORE_BTN_IDLE;
                break;
            }
            {
                uint32_t u32HeldS = (u32Tick - BmsCore_u32BtnPressedTick) / BMS_CORE_TICKS_PER_SEC;
                BmsCore_u16ButtonSeconds = (u32HeldS > UINT16_MAX) ? UINT16_MAX : (uint16_t)u32HeldS;
            }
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
 * @brief Ensure ALERT input remains armed on falling edge (avoiding storms if held Low by a fault).
 *
 * During low-power Sleep, BQ76952 Wake Comparator / Safety faults assert ALERT Low to wake CC2340
 * immediately instead of parking ALERT high-Z. Re-enables the edge interrupt only while ALERT reads High.
 *
 * @param[in] bLowPower  True when operating in low-power Sleep polling; false when awake.
 */
static void BmsCore_ParkAlert(bool bLowPower)
{
    (void)bLowPower;

    if (BmsCore_bAlertParked == true)
    {
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, BmsCore_u32AlertConfig);
        BmsCore_bAlertParked = false;
    }

    if (GPIO_read(CONFIG_GPIO_ALERT_IN) != 0u)
    {
        GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
        GPIO_enableInt(CONFIG_GPIO_ALERT_IN);
    }
}

/**
 * @brief Plan the next ClockP wakeup interval (10 ms awake or one-shot standby wait).
 */
static void BmsCore_PlanClock(void)
{
    uint32_t u32IdleTicks = BmsAfe_IdleTicks(BmsCore_u32Tick);
    bool     bButtonUp    = (BmsCore_bRawPressed == false) && (BmsCore_eBtnState == BMSCORE_BTN_IDLE);
    bool     bLowPower    = BmsAfe_LowPower();

    /* Keep ALERT armed when High so SRP/SRN current wake or safety faults wake standby immediately. */
    BmsCore_ParkAlert(bLowPower);

    /* Only switch to a long one-shot standby wait when idle, in 2 s low power, and SW1 is idle. */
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
 * @brief Evaluate automatic Storage mode entry and set @p pstSample->storageActive.
 *
 * @param[in,out] pstSample  Current reading snapshot.
 * @param[in]     u32Tick    Current 10 ms tick.
 */
static void BmsCore_EvalStorage(BmsAfe_Reading *pstSample, uint32_t u32Tick)
{
    /* Automatic Storage requires delay > 0, valid model, chart in SLEEP (11), disconnected, no SW1 wake. */
    bool bEligible = (BmsCore_u32StorageDelayTicks != 0u) &&
                     (pstSample->model.sampleValid == true) &&
                     (pstSample->model.batteryState == BMS_CORE_CHART_SLEEP) &&
                     (BmsCore_bConnected == false) &&
                     (BmsCore_bWakePending == false);
    uint8_t u8Ch;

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

    if (BmsCore_bStorageDue == false)
    {
        return;
    }

    /* Assert storageActive if any populated cell exceeds both storageMv and balance floor. */
    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        bool bUsed = (pstSample->cellMap & (1u << u8Ch)) != 0u;
        if ((bUsed == true) &&
            (pstSample->channelMv[u8Ch] > (int16_t)BmsCore_u16StorageTargetMv) &&
            (pstSample->channelMv[u8Ch] > (int16_t)BmsCore_u16BalanceFloorMv))
        {
            pstSample->storageActive = true;
            return;
        }
    }
}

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
 * @brief Select up to two highest non-adjacent populated cells above @p s16ThresholdMv.
 *
 * Follows BQ76952 TRM Section 10.1 and TI SLUAA81 non-adjacent channel dissipation limits.
 *
 * @param[in] pstSample       Current AFE reading snapshot.
 * @param[in] s16ThresholdMv  Minimum cell voltage (mV) required to balance.
 *
 * @return 16-bit VC channel bitmask for CB_ACTIVE_CELLS (0x0083).
 */
static uint16_t BmsCore_SelectPassiveMask(const BmsAfe_Reading *pstSample, int16_t s16ThresholdMv)
{
    uint16_t u16Mask     = 0u;
    uint16_t u16Excluded = 0u;
    uint8_t  u8Pass;

    /* Pick up to two highest cells per TRM 10.1 / SLUAA81 thermal dissipation rules. */
    for (u8Pass = 0u; u8Pass < BMS_CORE_MAX_PASSIVE_CELLS; u8Pass++)
    {
        int8_t  s8BestCh     = -1;
        int16_t s16HighestMv = s16ThresholdMv;
        uint8_t u8Ch;

        /* Scan only populated, unexcluded VC channels strictly above threshold. */
        for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
        {
            uint16_t u16Bit = (uint16_t)(1u << u8Ch);
            bool bCandidate = ((pstSample->cellMap & (uint16_t)(~u16Excluded) & u16Bit) != 0u);

            if ((bCandidate == true) && (pstSample->channelMv[u8Ch] > s16HighestMv))
            {
                s16HighestMv = pstSample->channelMv[u8Ch];
                s8BestCh     = (int8_t)u8Ch;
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
 * @brief Immediately stop all active and passive cell balancing.
 */
static void BmsCore_StopBalance(void)
{
    BmsCore_SetActiveEnable(false);
    BmsCore_eBalStage = BMSCORE_BAL_IDLE;
    BmsAfe_RequestBalance(0u);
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
    bool    bAwake;
    int16_t s16Min = INT16_MAX;
    int16_t s16Max = 0;
    uint8_t u8Ch;

    /* Only run balancing when awake in Standby (Charge disabled) or active Storage, with verified
     * AFE configuration, valid TS1 temperature within 10..60 C, and zero active safety faults. */
    bAwake = (BmsAfe_LowPower() == false) &&
             (pstSample->model.batteryState == BMS_CORE_CHART_STANDBY);

    if (((bAwake == false) && (pstSample->storageActive == false)) ||
        (pstSample->model.sampleValid == false) ||
        (pstSample->cellMap == 0u) ||
        ((pstSample->configFlags & BMS_AFE_CFG_VERIFIED) == 0u) ||
        (pstSample->ntcMeasured == false) ||
        (pstSample->ntcDc[0] <= BMS_CORE_BAL_MIN_TEMP_DC) ||
        (pstSample->ntcDc[0] >= BMS_CORE_BAL_MAX_TEMP_DC) ||
        (BmsCore_bChargeBlocked == true) ||
        (pstSample->activeAfeFaults != 0u) ||
        (pstSample->safety[1] != 0u) ||
        (pstSample->safety[3] != 0u) ||
        (pstSample->safety[5] != 0u))
    {
        return false;
    }

    /* Compute min/max across populated channels and abort on open wire or >= 4250 mV OV. */
    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        int16_t s16Mv;

        if ((pstSample->cellMap & (1u << u8Ch)) == 0u)
        {
            continue;
        }

        s16Mv = pstSample->channelMv[u8Ch];
        if ((s16Mv <= 0) || (s16Mv >= BMS_CORE_BAL_MAX_CELL_MV))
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

/**
 * @brief Step the Storage passive and staged Active/Passive balancing state machine.
 *
 * @param[in] pstSample  Current AFE reading snapshot.
 * @param[in] u32Tick    Current 10 ms tick.
 */
static void BmsCore_UpdateBalanceSm(const BmsAfe_Reading *pstSample, uint32_t u32Tick)
{
    int16_t  s16MinMv = 0;
    int16_t  s16MaxMv = 0;
    uint16_t u16DeltaMv;

    BmsCore_u32BalCheckedTick = u32Tick;

    /* Immediately halt both active and passive balancers if any safety gate fails. */
    if (BmsCore_IsBalanceSafe(pstSample, &s16MinMv, &s16MaxMv) == false)
    {
        BmsCore_StopBalance();
        return;
    }

    /* Storage mode overrides normal balancing using the slow sleep target voltage. */
    if (pstSample->storageActive == true)
    {
        int16_t s16Target = (BmsCore_u16StorageTargetMv > BmsCore_u16BalanceFloorMv)
                                ? (int16_t)BmsCore_u16StorageTargetMv
                                : (int16_t)BmsCore_u16BalanceFloorMv;
        BmsCore_SetActiveEnable(false);
        BmsCore_eBalStage = BMSCORE_BAL_IDLE;
        BmsAfe_RequestBalance(BmsCore_SelectPassiveMask(pstSample, s16Target));
        return;
    }

    /* Require valid monotonic thresholds and floor voltage above minimum threshold. */
    if (!BMS_ACTIVE_BALANCER_FITTED ||
        (s16MinMv <= (int16_t)BmsCore_u16BalanceFloorMv) ||
        (BmsCore_u8PassiveStopMv == 0u) ||
        (BmsCore_u8ActiveStartMv <= BmsCore_u8ActiveStopMv) ||
        (BmsCore_u8ActiveStopMv <= BmsCore_u8PassiveStopMv))
    {
        BmsCore_StopBalance();
        return;
    }

    u16DeltaMv = (uint16_t)((int32_t)s16MaxMv - (int32_t)s16MinMv);

    /* Step Active (high delta) -> Passive (medium delta) -> Idle (converged) state machine. */
    switch (BmsCore_eBalStage)
    {
        case BMSCORE_BAL_ACTIVE:
            /* Drop from Active to Passive trickle once cell spread converges to activeStopMv. */
            if (u16DeltaMv <= BmsCore_u8ActiveStopMv)
            {
                BmsCore_SetActiveEnable(false);
                BmsCore_eBalStage = BMSCORE_BAL_PASSIVE;
            }
            break;

        case BMSCORE_BAL_PASSIVE:
            /* Return to Active only after confirming the passive FETs are completely off. */
            if (u16DeltaMv >= BmsCore_u8ActiveStartMv)
            {
                BmsAfe_RequestBalance(0u);
                BmsCore_eBalStage = BMSCORE_BAL_IDLE;
                if (BmsAfe_PassiveOff() == true)
                {
                    BmsCore_eBalStage = BMSCORE_BAL_ACTIVE;
                }
            }
            else if (u16DeltaMv <= BmsCore_u8PassiveStopMv)
            {
                BmsCore_eBalStage = BMSCORE_BAL_IDLE;
            }
            break;

        case BMSCORE_BAL_IDLE:
        default:
            /* Enter Active stage when spread reaches activeStartMv and passive is off. */
            if (u16DeltaMv >= BmsCore_u8ActiveStartMv)
            {
                BmsAfe_RequestBalance(0u);
                if (BmsAfe_PassiveOff() == true)
                {
                    BmsCore_eBalStage = BMSCORE_BAL_ACTIVE;
                }
            }
            break;
    }

    /* Drive GPIO active enable or update BQ76952 CB_ACTIVE_CELLS bitmask cleanly. */
    BmsCore_SetActiveEnable(BmsCore_eBalStage == BMSCORE_BAL_ACTIVE);
    BmsAfe_RequestBalance((BmsCore_eBalStage == BMSCORE_BAL_PASSIVE)
                              ? BmsCore_SelectPassiveMask(pstSample, (int16_t)(s16MinMv + (int16_t)BmsCore_u8PassiveStopMv))
                              : 0u);
}

/*============================================================================*/
/*                        DIO23 CHARGE PROTECTION                             */
/*============================================================================*/

/**
 * @brief Refresh DIO23 charge blocking mask from all active OV/thermal/open-wire/OCC/AFE charge faults.
 *
 * Discharge-side faults (CUV, OCD1, OCD2, OCDL, OCD3, SW OCD, OTD, UTD) never cut off DIO23.
 */
static void BmsCore_ApplyCharge(void)
{
    BmsCore_bChargeBlocked = BmsCore_bFaultOv ||
                             BmsCore_bFaultHot ||
                             BmsCore_bFaultCold ||
                             BmsCore_bFaultOpenWire ||
                             BmsCore_bFaultOcc ||
                             BmsCore_bFaultAfeHw ||
                             BmsCore_bFaultAfeComm;
    BmsCore_bChargeHigh = (BmsCore_bChargeRequested == true) && (BmsCore_bChargeBlocked == false);
    GPIO_write(CONFIG_GPIO_MOS_SW, BmsCore_bChargeHigh ? 1u : 0u);
}

/**
 * @brief Convert BQ76952 CC2 reading and DA Configuration userA scale into signed milliamps.
 *
 * @param[in] pstReading  Latest AFE reading snapshot.
 *
 * @return Signed pack current in mA (+ charging, - discharging), or 0 if scale is invalid.
 */
static int32_t BmsCore_ReadingCurrentMa(const BmsAfe_Reading *pstReading)
{
    static const int32_t s_i32UnitTenthMa[4] = { 1, 10, 100, 1000 };

    if ((pstReading == NULL) || (pstReading->cc2Unit == 0u) || (pstReading->cc2Unit > 4u))
    {
        return 0;
    }

    return ((int32_t)pstReading->cc2Raw * s_i32UnitTenthMa[pstReading->cc2Unit - 1u]) / 10;
}

/**
 * @brief Debounce software CC2 charge (OCC) and discharge (OCD) overcurrent thresholds.
 *
 * Only OCC cuts off DIO23; OCD is tracked in active/latched faults and NV fault log only.
 *
 * @param[in] pstReading  Latest completed AFE reading snapshot.
 */
static void BmsCore_EvalCurrentFaults(const BmsAfe_Reading *pstReading)
{
    int32_t  s32CurrentMa;
    uint32_t u32ChgClr;
    int32_t  s32DisTrip;
    int32_t  s32DisClr;
    uint32_t u32NewSwFaults;
    uint32_t u32Rising;

    if ((pstReading == NULL) || (pstReading->cc2Unit == 0u) || (pstReading->cc2Unit > 4u))
    {
        return;
    }

    s32CurrentMa = BmsCore_ReadingCurrentMa(pstReading);
    u32ChgClr    = (BmsCore_u32MaxChargeMa * 9u) / 10u;
    s32DisTrip   = -(int32_t)BmsCore_u32MaxDischargeMa;
    s32DisClr    = -(int32_t)((BmsCore_u32MaxDischargeMa * 9u) / 10u);

    /* Charge overcurrent (OCC): blocks DIO23 once tripped, clears with 90% hysteresis. */
    if (s32CurrentMa > (int32_t)BmsCore_u32MaxChargeMa)
    {
        BmsCore_u8OccClearStreak = 0u;
        if (BmsCore_u8OccTripStreak < BMS_CORE_OC_TRIP_CYCLES)
        {
            BmsCore_u8OccTripStreak++;
        }
        if (BmsCore_u8OccTripStreak >= BMS_CORE_OC_TRIP_CYCLES)
        {
            BmsCore_bFaultOcc = true;
        }
    }
    else
    {
        BmsCore_u8OccTripStreak = 0u;
        if ((BmsCore_bFaultOcc == true) && (s32CurrentMa <= (int32_t)u32ChgClr))
        {
            if (BmsCore_u8OccClearStreak < BMS_CORE_OC_CLEAR_CYCLES)
            {
                BmsCore_u8OccClearStreak++;
            }
            if (BmsCore_u8OccClearStreak >= BMS_CORE_OC_CLEAR_CYCLES)
            {
                BmsCore_bFaultOcc = false;
            }
        }
        else
        {
            BmsCore_u8OccClearStreak = 0u;
        }
    }

    /* Discharge overcurrent (OCD): updates fault map/logs only (NEVER cuts off DIO23). */
    if (s32CurrentMa < s32DisTrip)
    {
        BmsCore_u8OcdClearStreak = 0u;
        if (BmsCore_u8OcdTripStreak < BMS_CORE_OC_TRIP_CYCLES)
        {
            BmsCore_u8OcdTripStreak++;
        }
        if (BmsCore_u8OcdTripStreak >= BMS_CORE_OC_TRIP_CYCLES)
        {
            BmsCore_bFaultOcd = true;
        }
    }
    else
    {
        BmsCore_u8OcdTripStreak = 0u;
        if ((BmsCore_bFaultOcd == true) && (s32CurrentMa >= s32DisClr))
        {
            if (BmsCore_u8OcdClearStreak < BMS_CORE_OC_CLEAR_CYCLES)
            {
                BmsCore_u8OcdClearStreak++;
            }
            if (BmsCore_u8OcdClearStreak >= BMS_CORE_OC_CLEAR_CYCLES)
            {
                BmsCore_bFaultOcd = false;
            }
        }
        else
        {
            BmsCore_u8OcdClearStreak = 0u;
        }
    }

    /* Record rising software overcurrent edges for telemetry and NV fault log. */
    u32NewSwFaults = (BmsCore_bFaultOcc ? (1u << BMS_AFE_FAULT_OCC_BIT) : 0u) |
                     (BmsCore_bFaultOcd ? (1u << BMS_AFE_FAULT_OCD_BIT) : 0u);
    u32Rising = u32NewSwFaults & ~BmsCore_u32SwFaults;
    if (u32Rising != 0u)
    {
        BmsAfe_NoteFaultEdges(u32Rising);
    }
    BmsCore_u32SwFaults         = u32NewSwFaults;
    BmsCore_u32SwLatchedFaults |= u32NewSwFaults;
}

/**
 * @brief Evaluate cell overvoltage hysteresis (>= 4250 mV trip, <= 4210 mV recover).
 *
 * Also trips immediately on BQ76952 Safety Status A COV or Safety Status C COVL.
 *
 * @param[in] pstReading    Latest AFE snapshot.
 * @param[in] bCellsValid   True if all mapped cells returned positive voltages.
 * @param[in] s16HighestMv  Highest mapped cell voltage in mV.
 */
static void BmsCore_EvalOvFault(const BmsAfe_Reading *pstReading, bool bCellsValid, int16_t s16HighestMv)
{
    /* Latch overvoltage immediately on cell >= 4250 mV or AFE COV/COVL fault bits. */
    if ((s16HighestMv >= BMS_CORE_OV_TRIP_MV) ||
        ((pstReading->safety[1] & BMS_CORE_AFE_SSA_COV_BIT) != 0u) ||
        ((pstReading->activeAfeFaults & (1u << 0)) != 0u))
    {
        BmsCore_bFaultOv = true;
        return;
    }

    /* Clear only when all populated cells read validly and fall <= 4210 mV hysteresis. */
    if ((bCellsValid == true) && (s16HighestMv <= BMS_CORE_OV_RECOVER_MV))
    {
        BmsCore_bFaultOv = false;
    }
}

/**
 * @brief Evaluate TS1 hot/cold charge cutoff hysteresis; open/short holds state.
 *
 * @param[in] pstReading  Latest AFE snapshot.
 */
static void BmsCore_EvalTs1Faults(const BmsAfe_Reading *pstReading)
{
    int16_t s16Ts1Dc = pstReading->ntcDc[0];

    /* Hold previous hot/cold fault states when TS1 is unmeasured or open/shorted. */
    if ((pstReading->ntcMeasured == false) ||
        (s16Ts1Dc <= BMS_CORE_TS1_MIN_VALID_DC) ||
        (s16Ts1Dc >= BMS_CORE_TS1_MAX_VALID_DC))
    {
        return;
    }

    /* Hysteresis loop for overtemperature: trip >= 60.0 C, clear <= 50.0 C. */
    if (s16Ts1Dc >= BMS_CORE_OTC_TRIP_DC)
    {
        BmsCore_bFaultHot = true;
    }
    else if (s16Ts1Dc <= BMS_CORE_OTC_RECOVER_DC)
    {
        BmsCore_bFaultHot = false;
    }

    /* Hysteresis loop for undertemperature: trip <= 10.0 C, clear >= 20.0 C. */
    if (s16Ts1Dc <= BMS_CORE_UTC_TRIP_DC)
    {
        BmsCore_bFaultCold = true;
    }
    else if (s16Ts1Dc >= BMS_CORE_UTC_RECOVER_DC)
    {
        BmsCore_bFaultCold = false;
    }
}

/**
 * @brief Update DIO23 charge cutoff state from the latest completed AFE reading.
 *
 * Drops DIO23 Low on COV, TS1 hot/cold, debounced open-wire (<= 0 mV / COV+CUV),
 * AFE OCC/Safety B/C latches, Die OT, Pin Temp, VREF/VSS, WDT, PF, or lost AFE comm.
 * CUV alone intentionally does not block charging so an undervoltage pack can recharge.
 *
 * @param[in] pstReading  Latest completed AFE reading snapshot.
 */
static void BmsCore_CheckCharge(const BmsAfe_Reading *pstReading)
{
    int16_t s16HighestMv = 0;
    bool    bHasCells    = (pstReading->cellMap != 0u);
    bool    bCellsValid  = bHasCells;
    bool    bOpenWireNow;
    uint8_t u8Ch;

    /* Find highest populated cell voltage and check every mapped channel for open-wire <= 0 mV. */
    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        if ((pstReading->cellMap & (1u << u8Ch)) == 0u)
        {
            continue;
        }

        if (pstReading->channelMv[u8Ch] <= 0)
        {
            bCellsValid = false;
        }

        if (pstReading->channelMv[u8Ch] > s16HighestMv)
        {
            s16HighestMv = pstReading->channelMv[u8Ch];
        }
    }

    /* Update latched overvoltage, TS1 hot/cold, and CC2 charge/discharge overcurrent flags. */
    BmsCore_EvalOvFault(pstReading, bCellsValid, s16HighestMv);
    BmsCore_EvalTs1Faults(pstReading);
    BmsCore_EvalCurrentFaults(pstReading);

    /* Debounce open-wire / broken cell tap condition once cell channels are populated. */
    bOpenWireNow = ((bHasCells == true) && (bCellsValid == false)) ||
                   ((pstReading->activeAfeFaults & (1u << 13)) != 0u);
    if (bOpenWireNow == true)
    {
        if (BmsCore_u8OpenWireStreak < BMS_CORE_OPEN_WIRE_CYCLES)
        {
            BmsCore_u8OpenWireStreak++;
        }
        if (BmsCore_u8OpenWireStreak >= BMS_CORE_OPEN_WIRE_CYCLES)
        {
            BmsCore_bFaultOpenWire = true;
        }
    }
    else
    {
        BmsCore_u8OpenWireStreak = 0u;
        BmsCore_bFaultOpenWire   = false;
    }

    /* Block charging on OCC, charge Safety B/C latches, Die/Pin Temp, WDT, VREF/VSS, or PF.
     * Discharge faults (CUV, OCD1, OCD2, OCDL, OCD3, OTD, UTD) are excluded intentionally. */
    BmsCore_bFaultAfeHw = ((pstReading->safety[1] & BMS_CORE_AFE_SSA_OCC_BIT) != 0u) ||
                          ((pstReading->safety[3] & BMS_CORE_AFE_SSB_CHARGE_MASK) != 0u) ||
                          ((pstReading->safety[5] & BMS_CORE_AFE_SSC_CHARGE_MASK) != 0u) ||
                          ((pstReading->activeAfeFaults & BMS_CORE_AFE_FAULT_BLOCK_MASK) != 0u);

    /* A fresh completed measurement cycle clears any prior AFE communication stale fault. */
    BmsCore_bFaultAfeComm = false;

    BmsCore_ApplyCharge();
}

/*============================================================================*/
/*                              SWI EXECUTION                                 */
/*============================================================================*/

/**
 * @brief Callback invoked by the AFE engine when the 32-byte cell burst completes.
 *
 * @param[in,out] pstSample  Reading being populated for this cycle.
 * @param[in]     u32Tick    Current 10 ms tick.
 */
static void BmsCore_OnCellsReady(BmsAfe_Reading *pstSample, uint32_t u32Tick)
{
    uint32_t u32Period  = BmsAfe_LowPower() ? BMS_CORE_LP_PERIOD_TICKS : BMS_CORE_PERIOD_TICKS;
    int32_t  s32CurrMa  = BmsCore_ReadingCurrentMa(pstSample);

    BmsModels_Step(pstSample->channelMv, pstSample->cellMap, u32Tick, u32Period, s32CurrMa, BmsCore_bConnected,
                   BmsCore_bWakePending ? 1u : BmsCore_u16ButtonSeconds, &pstSample->model);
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
    if (BmsCore_bAlertWakeIrq == true)
    {
        BmsCore_bAlertWakeIrq = false;
        BmsCore_bWakePending  = true;
        BmsCore_u32WakeTick   = BmsCore_u32Tick;
    }
    BmsCore_StepButtonSm(BmsCore_u32Tick);
    bFastWake = (BmsCore_bWakePending == true) && ((BmsCore_u32Tick - BmsCore_u32WakeTick) < BMS_CORE_WAKE_FAST_TICKS);

    /* Open seqlock odd guard before publishing any new AFE measurement snapshot. */
    BmsCore_u32Seq++;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);

    /* Advance non-blocking BQ76952 state machine; when a full cycle finishes, update charge & balance. */
    if (BmsAfe_Step(BmsCore_u32Tick, BmsCore_OnCellsReady) == true)
    {
        const BmsAfe_Reading *pstLatest = BmsAfe_Latest();

        BmsCore_bHaveReading       = true;
        BmsCore_u32LastReadingTick = BmsCore_u32Tick;
        BmsCore_CheckCharge(pstLatest);
        BmsCore_UpdateBalanceSm(pstLatest, BmsCore_u32Tick);

        /* Enter 5 s low-power polling only in chart Sleep with BLE disconnected and no recent wake. */
        bLowPowerWanted = (BmsChart_InSleep() == true) && (BmsCore_bConnected == false) && (bFastWake == false);
        if (bLowPowerWanted != BmsCore_bLowPowerWanted)
        {
            BmsCore_bLowPowerWanted = bLowPowerWanted;
            BmsAfe_SetLowPower(bLowPowerWanted);
        }
    }
    else if ((BmsAfe_EngineState() == (uint8_t)BMS_AFE_ST_RECOVER) ||
             ((BmsCore_bHaveReading == true) && (BmsAfe_LowPower() == false) &&
              ((BmsCore_u32Tick - BmsCore_u32LastReadingTick) > BMS_CORE_STALE_TICKS)))
    {
        /* Drop DIO23 Low immediately if AFE I2C enters RECOVER or goes > 3 s stale while awake. */
        if (BmsCore_bFaultAfeComm == false)
        {
            BmsCore_bFaultAfeComm = true;
            BmsCore_ApplyCharge();
        }
    }

    /* Immediately exit 5 s low power if BLE connected or SW1 triggered a wake burst. */
    if (((BmsCore_bConnected == true) || (bFastWake == true)) && (BmsCore_bLowPowerWanted == true))
    {
        BmsCore_bLowPowerWanted = false;
        BmsAfe_SetLowPower(false);
    }

    /* Failsafe: turn off active balancer if AFE readings stop arriving for > 3 cycles. */
    if ((BmsCore_bActiveEnabled == true) &&
        ((BmsCore_u32Tick - BmsCore_u32BalCheckedTick) > (3u * BMS_CORE_PERIOD_TICKS)))
    {
        BmsCore_StopBalance();
    }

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

    /* Derive integer ClockP ticks per 10 ms core tick from DPL timer resolution. */
    u32TickUs = ClockP_getSystemTickPeriod();
    if ((u32TickUs == 0u) || ((BMS_CORE_TICK_US % u32TickUs) != 0u))
    {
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
        return false;
    }

    /* Construct RTC-backed ClockP timer (initially stopped until GPIOs/AFE open). */
    ClockP_Params_init(&stClockParams);
    stClockParams.period    = u32Period;
    stClockParams.startFlag = false;

    if (ClockP_construct(&BmsCore_stClock, BmsCore_ClockIsr, u32Period, &stClockParams) == NULL)
    {
        SwiP_destruct(&BmsCore_stSwi);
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

    /* Register SWI wake callback, open BQ76952 engine with thresholds, and start 10 ms tick. */
    BmsAfe_SetWakeFn(BmsCore_WakeSwi);
    (void)BmsAfe_Open(CONFIG_I2C_BMS, pstThresholds);

    ClockP_start(ClockP_handle(&BmsCore_stClock));
    BmsCore_bRunning = true;
    return true;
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
 * @brief Apply runtime current protection limits and nominal pack capacity from BmsConfig.
 */
void BmsCore_SetCurrentLimits(uint32_t u32MaxChargeMa, uint32_t u32MaxDischargeMa, uint16_t u16CapacityMah)
{
    uintptr_t uKey = HwiP_disable();

    BmsCore_u32MaxChargeMa    = (u32MaxChargeMa > 0u) ? u32MaxChargeMa : BMS_CORE_DEFAULT_CHG_MAX_MA;
    BmsCore_u32MaxDischargeMa = (u32MaxDischargeMa > 0u) ? u32MaxDischargeMa : BMS_CORE_DEFAULT_DIS_MAX_MA;
    BmsModels_SetCapacity(u16CapacityMah);
    HwiP_restore(uKey);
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
        *pstOut = *BmsAfe_Latest();
        pstOut->activeAfeFaults  |= BmsCore_u32SwFaults;
        pstOut->latchedAfeFaults |= BmsCore_u32SwLatchedFaults;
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
