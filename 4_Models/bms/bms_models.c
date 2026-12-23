/**
 * @file  bms_models.c
 * @brief Wrapper that feeds the generated MATLAB models each AFE reading:
 *        the voltage-based SOC estimator (soc_v003) and the battery state
 *        chart (stt_v002, via bms_chart.c). Generated code is not modified;
 *        all adaptation (filtering, gap handling, seeding) happens here.
 *
 * Context: the BMS software interrupt (bms_core.c), on completion of each
 * cell burst. Target spacing is 100 ms awake and 2 s in low power.
 */
#include "bms_models.h"
#include "bms_ocv.h"
#include "../generated/soc_v003/asw_batt_soc_vol_based_est_V003.h" /* SOC model API and its state */
#include <math.h>                                                  /* fabsf                       */
#include <stddef.h>                                                /* NULL                        */

/* Chart wrapper and generated chart symbols (defined in bms_chart.c). */
extern void BmsChart_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds);
extern void asw_batt_stt_machine_V002_initialize(void); /* generated chart init     */
extern uint8_T rtVnx_asw_batt_stt;                      /* generated chart output   */

/* SOC model inputs: declared extern by the generated code, owned here. */
real32_T rtVxx_bsw_batt_voltage;          /* filtered mean cell voltage, volts */
real32_T rtasw_batt_soc_volt_based_est_e; /* estimator enable (1.0 = run)      */

static uint32_t lastTick;   /* 10 ms tick of the previous reading                 */
static uint32_t lastPeriod; /* reading period (ticks) of the previous reading     */
static uint16_t lastMap;    /* cell map of the previous reading                   */
static uint32_t socGained;
static uint32_t cycleBase = 1u;
static volatile uint32_t totalCycles = 1u;

/**
 * @brief Restore persisted whole charge cycle baseline from NV usage record at boot.
 *
 * @param[in] count  Saved cycle count returned by BmsUsage_SavedCycles() (from app_main.c).
 */
void BmsModels_RestoreCycles(uint32_t count)
{
    /* Anchor whole cycle accumulator and telemetry total to restored NV baseline. */
    cycleBase = count;
    totalCycles = count;
}

/**
 * @brief Read total whole charge cycles tracked across NVM restore and live runtime.
 *
 * @return Total whole cycle count (atomic 32-bit read for BLE task).
 */
uint32_t BmsModels_TotalCycles(void)
{
    return totalCycles;
}

static BmsOcv_Curve activeCurve = BMS_OCV_LIPO;
static volatile uint32_t ocvEpoch;
static uint32_t appliedOcvEpoch;

void BmsModels_SetChemistry(const char *pcszChemistry)
{
    BmsOcv_Curve nextCurve = BmsOcv_SetChemistry(pcszChemistry);

    if (nextCurve != activeCurve)
    {
        activeCurve = nextCurve;
        ocvEpoch++;
    }
}

void BmsModels_NotifyOcvUpdated(void)
{
    if (BmsOcv_ActiveCurve() == BMS_OCV_CUSTOM)
    {
        activeCurve = BMS_OCV_CUSTOM;
        ocvEpoch++;
    }
}
static uint8_t previousSoc;
static bool socBaseline;
static uint8_t warmup;      /* readings since the last re-seed, saturates at 20   */
static float history[2];    /* the two previous mean voltages (median filter)    */
static bool started;        /* generated models initialised                       */
static uint8_t lastChargeExit;
static uint32_t validSteps;

/* SkyRC torn-scan guard, charge pause ride-through, and Sleep wakeup states. */
#define BMS_MODELS_SPREAD_JUMP_MV   (80u)     /* sudden 1-scan delta jump blocked as pulse glitch */
#define BMS_MODELS_SPREAD_STREAK    (8u)      /* accept persistent spread after 800 ms            */
#define BMS_MODELS_CHG_DROP_V       (0.0003F) /* clamp drops > 0.3 mV below peak (< -0.5 mV/s)   */
#define BMS_MODELS_CHG_HOLD_STEPS   (50u)     /* bridge charger/balance pauses up to 5.0 s        */
#define BMS_MODELS_SLEEP_WAKE_STEPV (0.010F)  /* 10 mV shift in Sleep triggers fast wake          */

static bool     bCleanBase;
static uint16_t u16CleanSpreadMv;
static float    fCleanMeanV;
static uint16_t u16CleanMinMv;
static uint16_t u16CleanMaxMv;
static uint8_t  u8SpreadStreak;
static float    fChargeFilterV;
static uint8_t  u8ChargeDropHold;
static bool     bSleepAnchor;
static float    fSleepAnchorV;

/*
 * Voltage-only direction guards around the V002 chart (the chart is not
 * modified; only its slope input is conditioned, awake cadence only).
 * Log bms-20261208-122725: at 28 A on the flat part of the curve the cell
 * slope was only ~-0.43 mV/s, so noise windows flatter than -0.1 mV/s for
 * 10 s (or one noisy rising sample) dropped Discharge to Standby, and the
 * chart cannot re-enter Discharge below -0.5 mV/s. When the load stopped,
 * the rebound (+1 mV/s, still +0.4 mV/s 30 s later) was taken as Charge.
 *   1. In Discharge: a rise must persist 2 s and a flat slope 15 s before the
 *      chart sees it (it then adds its own 10 s: ~25 s for a flat exit). A
 *      real stop rebounds strongly and still exits in ~2 s.
 *   2. For 60 s after Discharge ends, a rising slope is not passed on
 *      (rebound is not charging); a charger is recognised after that.
 *   3. For 25 s after Charge ends, a falling slope is not passed on
 *      (relaxation is not a load).
 *   4. In Charge (at or under the chart's 4.19 V CV limit): log
 *      bms-20261208-122725 charged on the plateau at ~0.03 mV/s, under the
 *      chart's 0.1 mV/s "flat" limit, so it dropped to Standby after 10 s
 *      with the charger still on and could not re-enter (+0.5 mV/s). A flat
 *      slope is held while the filtered voltage still rises 1 mV per minute;
 *      a minute without that rise passes the flat slope on (chart: +10 s).
 *      A fall of under 3 mV from the Charge peak (+-2 mV cell noise, or the
 *      pause clamp in BmsModels_FilterVoltage letting go) is held up to 5 s;
 *      a charger removed drops far more and still exits at once. Above
 *      4.19 V the chart's own CV termination decides flat stretches.
 */
#define BMS_MODELS_DSG_RISE_STEPS   (20u)      /* 2 s of rise before leaving Discharge        */
#define BMS_MODELS_DSG_FLAT_STEPS   (150u)     /* 15 s flat hold (+10 s chart exit = 25 s)    */
#define BMS_MODELS_DSG_HOLD_SLOPE   (-0.0002F) /* V/s: resets the chart's exit counter only   */
#define BMS_MODELS_DSG_REBOUND_STEPS (600u)    /* 60 s: no Charge from post-load rebound      */
#define BMS_MODELS_CHG_RELAX_STEPS  (250u)     /* 25 s: no Discharge from post-charge relaxing */
#define BMS_MODELS_CHG_FLAT_STEPS   (600u)     /* 60 s window for a slow charge to rise ...   */
#define BMS_MODELS_CHG_RISE_V       (0.001F)   /* ... 1 mV (0.017 mV/s) in filtered voltage   */
#define BMS_MODELS_CHG_HOLD_SLOPE   (0.0002F)  /* V/s: resets the chart's exit counter only   */
#define BMS_MODELS_CHG_CV_V         (4.19F)    /* the chart's own CV-termination voltage      */
#define BMS_MODELS_CHG_DIP_V        (0.003F)   /* a fall under 3 mV from the peak is a dip ... */
#define BMS_MODELS_CHG_FALL_STEPS   (50u)      /* ... held for at most 5 s                     */

/* Post-charge / post-discharge SOC relaxation damping: prevent 4-5% jumps from IR rebound. */
#define BMS_SOC_HOLD_TICKS      (3000u)   /* 30 s from the transition to Standby */
#define BMS_SOC_WINDOW_TICKS    (21000u)  /* damp smaller reversals for 210 s */
#define BMS_SOC_SLEW_PER_TICK   (0.0003F) /* 0.03 percentage points/s, 10 ms ticks */
#define BMS_SOC_RESEED_PCT      (12.0F)   /* large changes are outside the relaxation model */

static uint8_t  u8DsgRiseSteps;    /* consecutive rising readings while in Discharge   */
static uint8_t  u8DsgFlatSteps;    /* consecutive flat readings while in Discharge     */
static uint16_t u16ChgFlatSteps;   /* flat readings in Charge since the last 1 mV rise */
static float    fChgAnchorV;       /* filtered voltage at the last rise in Charge      */
static float    fChgPeakV;         /* highest filtered voltage in this Charge          */
static uint8_t  u8ChgFallSteps;    /* consecutive held falling readings in Charge      */
static uint16_t u16ReboundSteps;   /* readings left in the post-discharge guard        */
static uint16_t u16RelaxSteps;     /* readings left in the post-charge guard           */
static bool     bDisplaySocInit;   /* fDisplaySoc seeded from OCV model                */
static float    fDisplaySoc;       /* relaxation-damped SOC (%) reported in telemetry  */
static uint32_t u32SocExitTick;    /* 10 ms time base, independent of sampling rate     */
static uint8_t  u8SocRelaxDir;     /* 1 = post-charge (damp drop), 2 = post-dsg (rise) */
/* The SOC model's own slope output. It publishes rtVxx_asw_filtered_voltage_deri
 * only on its 1 s sub-rate and the chart reads the held value in between, so the
 * guarded value is written just for the chart step and the model's value is put
 * back afterwards: the guard never reads its own output. */
static float    fModelSlope;

static float median(float a, float b, float c);

/**
 * @brief Restart the Charge guard at the present filtered voltage (outside Charge, or after a re-seed).
 */
static void BmsModels_ResetChargeGuard(void)
{
    u16ChgFlatSteps = 0u;
    u8ChgFallSteps  = 0u;
    fChgAnchorV     = rtVxx_asw_filtered_voltage;
    fChgPeakV       = rtVxx_asw_filtered_voltage;
}

/**
 * @brief Charge guard (item 4 above): hold slow plateau charging and small dips in Charge.
 *
 * - A falling slope (the chart's immediate exit) is held while the filtered voltage is less
 *   than 3 mV under its Charge peak, for at most 5 s: noise, or a released pause clamp.
 *   A charger removed drops the voltage by far more and still exits at once.
 * - A flat slope is held while the filtered voltage still rises 1 mV per 60 s; after a
 *   minute without that rise the chart sees at most a flat slope (it then exits in 10 s,
 *   even through noise); a later 1 mV rise restarts the hold.
 * - Above 4.19 V the chart's own CV termination decides flat stretches.
 *
 * @param[in] fSlope  The model's slope for this step, V/s.
 *
 * @return The slope the chart sees this step.
 */
static float BmsModels_GuardCharge(float fSlope)
{
    float fV   = rtVxx_asw_filtered_voltage;
    float fOut = fSlope;

    fChgPeakV = (fV > fChgPeakV) ? fV : fChgPeakV;

    if (fSlope < -0.0005F) /* the chart would leave at once */
    {
        if (((fChgPeakV - fV) < BMS_MODELS_CHG_DIP_V) && (u8ChgFallSteps < BMS_MODELS_CHG_FALL_STEPS))
        {
            u8ChgFallSteps++;
            fOut = BMS_MODELS_CHG_HOLD_SLOPE;
        }

        return fOut;
    }

    u8ChgFallSteps = 0u;

    if ((fV >= (fChgAnchorV + BMS_MODELS_CHG_RISE_V)) || (fV > BMS_MODELS_CHG_CV_V))
    {
        u16ChgFlatSteps = 0u; /* 1 mV up within the window, or in CV: the chart decides */
        fChgAnchorV     = fV;
    }
    else if (u16ChgFlatSteps < BMS_MODELS_CHG_FLAT_STEPS)
    {
        u16ChgFlatSteps++; /* no 1 mV rise yet: hold while the window runs */
        fOut = (fSlope < BMS_MODELS_CHG_HOLD_SLOPE) ? BMS_MODELS_CHG_HOLD_SLOPE : fSlope;
    }
    else
    {
        /* A minute with no 1 mV rise: not charging. A noisy positive slope would keep
         * resetting the chart's 10 s flat counter, so it sees at most a flat slope. */
        fOut = (fSlope > 0.0F) ? 0.0F : fSlope;
    }

    return fOut;
}

/**
 * @brief Condition the chart's slope input against flat-discharge drop-outs and rebound/relaxation (see above).
 *
 * SWI context only, like all model state here. Awake cadence only: Sleep keeps its own wake logic.
 *
 * @param[in] u32PeriodTicks  Reading cadence (10 awake).
 * @param[in] bReseeded       True after a gap or rate switch: all guards restart.
 *
 * @return true if the chart input was replaced (the caller restores fModelSlope after the chart step).
 */
static bool BmsModels_GuardSlope(uint32_t u32PeriodTicks, bool bReseeded)
{
    float fSlope = fModelSlope;

    if ((bReseeded == true) || (u32PeriodTicks >= 100u))
    {
        u8DsgRiseSteps  = 0u;
        u8DsgFlatSteps  = 0u;
        u16ReboundSteps = 0u;
        u16RelaxSteps   = 0u;
        BmsModels_ResetChargeGuard();

        return false; /* Sleep cadence keeps its own wake logic; a re-seed starts flat */
    }

    if (rtVnx_asw_batt_stt == 3u) /* CHARGE */
    {
        fSlope = BmsModels_GuardCharge(fSlope);
    }
    else
    {
        BmsModels_ResetChargeGuard(); /* Charge starts from the voltage it enters at */
    }

    if (rtVnx_asw_batt_stt == 2u) /* DISCHARGE */
    {
        if (fSlope > 0.0005F) /* the chart would leave at once */
        {
            u8DsgFlatSteps = 0u;
            if (u8DsgRiseSteps < BMS_MODELS_DSG_RISE_STEPS)
            {
                u8DsgRiseSteps++;
                fSlope = BMS_MODELS_DSG_HOLD_SLOPE;
            }
        }
        else if (fSlope > -0.0001F) /* the chart's exit counter would count */
        {
            u8DsgRiseSteps = 0u;
            if (u8DsgFlatSteps < BMS_MODELS_DSG_FLAT_STEPS)
            {
                u8DsgFlatSteps++;
                fSlope = BMS_MODELS_DSG_HOLD_SLOPE;
            }
        }
        else /* clearly falling: discharge confirmed */
        {
            u8DsgRiseSteps = 0u;
            u8DsgFlatSteps = 0u;
        }
    }
    else
    {
        u8DsgRiseSteps = 0u;
        u8DsgFlatSteps = 0u;

        if (rtVnx_asw_batt_stt == 0u) /* STANDBY: the guards after a load or a charge */
        {
            if ((u16ReboundSteps > 0u) && (fSlope > 0.0F))
            {
                fSlope = 0.0F; /* rebound after a load is not charging */
            }

            if ((u16RelaxSteps > 0u) && (fSlope < 0.0F))
            {
                fSlope = 0.0F; /* relaxation after a charge is not a load */
            }
        }
    }

    if (u16ReboundSteps > 0u)
    {
        u16ReboundSteps--;
    }

    if (u16RelaxSteps > 0u)
    {
        u16RelaxSteps--;
    }

    rtVxx_asw_filtered_voltage_deri = fSlope; /* this chart step only */

    return true;
}

/**
 * @brief Guard against charger-pulse torn AFE scans, apply charge pause hold, and accelerate Sleep wake.
 *
 * @param[in,out] pfMean          Pack-mean single-cell voltage (V); replaced with clean hold on torn scans.
 * @param[in,out] pu16MinMv       Lowest cell voltage (mV) passed to V002 chart.
 * @param[in,out] pu16MaxMv       Highest cell voltage (mV) passed to V002 chart.
 * @param[in]     u32PeriodTicks  Active cadence in 10 ms ticks (10 = awake, 200/500 = Sleep).
 * @param[in]     bReseeded       True if models were re-seeded on this step.
 *
 * @return Conditioned cell mean voltage (V) fed into V003 SOC/slope estimator.
 */
static float BmsModels_FilterVoltage(float *pfMean, uint16_t *pu16MinMv, uint16_t *pu16MaxMv,
                                     uint32_t u32PeriodTicks, bool bReseeded)
{
    uint16_t u16SpreadMv = (uint16_t)(*pu16MaxMv - *pu16MinMv);
    float    fFiltered;

    if (bReseeded == true)
    {
        /* Reset torn-scan, charge-hold, and Sleep baseline trackers after gaps or rate switches. */
        bCleanBase       = false;
        u8SpreadStreak   = 0u;
        u8ChargeDropHold = 0u;
        fChargeFilterV   = *pfMean;
        bSleepAnchor     = false;
    }

    if (u32PeriodTicks < 100u)
    {
        /* Awake mode (100 ms): reject isolated scans whose spread suddenly jumps >= 150 mV (SkyRC pulse skew). */
        if ((bCleanBase == true) &&
            (u16SpreadMv > (uint16_t)(u16CleanSpreadMv + BMS_MODELS_SPREAD_JUMP_MV)) &&
            (u8SpreadStreak < BMS_MODELS_SPREAD_STREAK))
        {
            u8SpreadStreak++;
            *pfMean    = fCleanMeanV;
            *pu16MinMv = u16CleanMinMv;
            *pu16MaxMv = u16CleanMaxMv;
        }
        else
        {
            bCleanBase       = true;
            u16CleanSpreadMv = u16SpreadMv;
            fCleanMeanV      = *pfMean;
            u16CleanMinMv    = *pu16MinMv;
            u16CleanMaxMv    = *pu16MaxMv;
            u8SpreadStreak   = 0u;
        }

        bSleepAnchor = false;
        fFiltered    = median(history[0], history[1], *pfMean);
        history[0]   = history[1];
        history[1]   = *pfMean;

        if (rtVnx_asw_batt_stt == 3u)
        {
            /* While charging, ride through transient SkyRC PWM/balance pauses up to 5.0 s
             * so torn-scan dips > 0.3 mV never trip V002's zero-debounce -0.5 mV/s cutoff. */
            if ((fFiltered < (fChargeFilterV - BMS_MODELS_CHG_DROP_V)) &&
                (u8ChargeDropHold < BMS_MODELS_CHG_HOLD_STEPS))
            {
                u8ChargeDropHold++;
                fFiltered = fChargeFilterV;
            }
            else
            {
                u8ChargeDropHold = 0u;
                fChargeFilterV   = fFiltered;
            }
        }
        else
        {
            u8ChargeDropHold = 0u;
            fChargeFilterV   = fFiltered;
        }

        return fFiltered;
    }

    /* Low-power Sleep mode: bypass 3-sample median lag and wake immediately on >= 10 mV shift
     * instead of waiting up to 10 slow polls for V003's TID[1] derivative timer. */
    u8ChargeDropHold = 0u;
    history[0]       = *pfMean;
    history[1]       = *pfMean;
    fChargeFilterV   = *pfMean;

    if (bSleepAnchor == false)
    {
        fSleepAnchorV = *pfMean;
        bSleepAnchor  = true;
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    else if (((rtVnx_asw_batt_stt == 11u) || (rtVnx_asw_batt_stt == 12u)) &&
             (fabsf(*pfMean - fSleepAnchorV) >= BMS_MODELS_SLEEP_WAKE_STEPV))
    {
        rtVxx_asw_filtered_voltage_deri = *pfMean - fSleepAnchorV;
    }
    else
    {
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }

    return *pfMean;
}

/**
 * @brief Compute 3-sample median to suppress single-sample voltage spikes before SOC differentiation.
 *
 * @param[in] a  Two-samples-ago mean cell voltage (V).
 * @param[in] b  Previous-sample mean cell voltage (V).
 * @param[in] c  Current-sample mean cell voltage (V).
 *
 * @return Middle value of (a, b, c) in Volts.
 */
static float median(float a, float b, float c)
{
    /* Order the first two samples so a <= b before clamping c into [a, b]. */
    if (a > b)
    {
        float swap = a;
        a = b;
        b = swap;
    }

    /* Return middle sample so any isolated 1-step transient spike is discarded. */
    return c < a ? a : (c > b ? b : c);
}

/* Smooth only the reported percentage. Protection, the chart and the generated
 * cycle integrator still see the underlying measurements. A voltage rebound can
 * reach the estimator before the chart's slope guard has decided to exit. */
static uint8_t BmsModels_DisplaySoc(float target, uint32_t tick, uint32_t interval)
{
    float diff;
    bool  fallingAfterCharge;
    bool  risingAfterLoad;

    target = (target < 0.0F) ? 0.0F : ((target > 100.0F) ? 100.0F : target);
    diff = target - fDisplaySoc;
    fallingAfterCharge = (diff < 0.0F) && ((rtVnx_asw_batt_stt == 3u) || (u8SocRelaxDir == 1u));
    risingAfterLoad    = (diff > 0.0F) && ((rtVnx_asw_batt_stt == 2u) || (u8SocRelaxDir == 2u));

    if (!bDisplaySocInit || (fabsf(diff) > BMS_SOC_RESEED_PCT) || (target <= 0.0F) ||
        ((target >= 99.99F) && (fDisplaySoc >= 99.0F)))
    {
        fDisplaySoc     = target;
        bDisplaySocInit = true;
        u8SocRelaxDir   = 0u;
    }
    else if (!fallingAfterCharge && !risingAfterLoad)
    {
        fDisplaySoc = target;
    }
    else if (u8SocRelaxDir != 0u)
    {
        uint32_t elapsed = tick - u32SocExitTick;
        if (elapsed > BMS_SOC_HOLD_TICKS)
        {
            uint32_t moving = elapsed - BMS_SOC_HOLD_TICKS;
            /* Do not catch up a long acquisition gap in a single sample. */
            uint32_t dt = (interval < moving) ? interval : moving;
            float limit = BMS_SOC_SLEW_PER_TICK * (float)((dt > 200u) ? 200u : dt);
            fDisplaySoc += (diff > limit) ? limit : ((diff < -limit) ? -limit : diff);
        }
    }
    /* Continue the ramp past 210 s if necessary. Expiring while a difference
     * remains would reintroduce a visible jump at the timeout. */
    if ((u8SocRelaxDir != 0u) && ((tick - u32SocExitTick) >= BMS_SOC_WINDOW_TICKS) &&
        (fabsf(target - fDisplaySoc) < 0.001F))
    {
        u8SocRelaxDir = 0u;
    }

    /* Match V003's full-charge rounding and keep 99.x below 100. */
    if (fDisplaySoc >= 99.99F)
    {
        return 100u;
    }
    return (fDisplaySoc >= 99.0F) ? 99u : (uint8_t)(fDisplaySoc + 0.5F);
}

/**
 * @brief Execute one BMS SOC/cycle/chart step using a completed BQ76952 cell reading burst.
 *
 * @param[in]  cells          16 raw AFE channel voltages in mV (from BmsAfe_Reading.channelMv).
 * @param[in]  cellMap        Bitmask of populated VC channels (0xC3FF on 12S).
 * @param[in]  tick           Current 10 ms core tick count (from bms_core.c).
 * @param[in]  periodTicks    Active sampling cadence in ticks (10 = 100 ms awake, 500 = 5 s sleep).
 * @param[in]  connected      True while a BLE central is connected (from bms_core.c).
 * @param[in]  buttonSeconds  Debounced SW1 hold duration in whole seconds (from bms_core.c).
 * @param[out] result         Destination BmsModel_Result embedded in the AFE reading snapshot.
 */
void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, bool connected,
                    uint16_t buttonSeconds, BmsModel_Result *result)
{
    uint16_t minMv = UINT16_MAX, maxMv = 0; /* lowest / highest used cell, mV         */
    uint32_t sum = 0;                       /* sum of used cells, mV (16 x 5500 fits) */
    uint8_t count = 0, i;                   /* used cells, channel index              */
    float mean, filtered;                   /* mean cell voltage, after the median    */
    uint8_t previousState;

    /* Reject null output buffer so SWI never dereferences invalid pointer. */
    if (result == NULL) /* nowhere to report: nothing to do */
    {
        return;
    }

    /* Preserve persistent cumulative counters in result before checking current sample validity. */
    result->socGained = socGained;
    result->cycleCount = (float)totalCycles;
    result->ready = 0; /* not ready until this reading proves valid */
    result->sampleValid = false;
    result->steps = validSteps;
    result->lastChargeExit = lastChargeExit;

    /* Reset warmup if no cells array or empty channel mask is supplied. */
    if (cells == NULL || cellMap == 0) /* no data or no cells configured */
    {
        warmup = 0; /* start the 20-sample warm-up again later */

        return;
    }

    /* Validate every populated channel and extract min, max, and sum for mean cell voltage. */
    for (i = 0; i < 16; i++) /* the 16 AFE channels */
    {
        /* Skip unpopulated BQ76952 pins (e.g. VC11..VC14 shorted on 12S). */
        if ((cellMap & (1u << i)) == 0u) /* channel not used on this pack */
        {
            continue;
        }

        /* Invalidate entire step on open-wire (<= 0 mV) or implausible ADC spike (> 5500 mV). */
        if (cells[i] <= 0 || cells[i] > 5500) /* open wire or implausible: do not feed the models */
        {
            warmup = 0;

            return;
        }

        if ((uint16_t)cells[i] < minMv) /* new lowest cell */
        {
            minMv = (uint16_t)cells[i];
        }

        if ((uint16_t)cells[i] > maxMv) /* new highest cell */
        {
            maxMv = (uint16_t)cells[i];
        }

        sum += (uint16_t)cells[i]; /* for the mean */
        count++;
    }

    /* Run Simulink model initialization once on the very first valid AFE burst. */
    if (!started) /* first valid reading: initialise both generated models once */
    {
        asw_batt_soc_vol_based_est_V003_initialize();
        asw_batt_stt_machine_V002_initialize();
        started = true;
    }

    if (appliedOcvEpoch != ocvEpoch)
    {
        appliedOcvEpoch                        = ocvEpoch;
        rtM_j->Timing.TaskCounters.TID[1]      = 0U;
        rtDW_l.is_active_c3_asw_batt_soc_vol_b = 0U;
        bDisplaySocInit                        = false;
        u8SocRelaxDir                          = 0u;
    }

    /* Convert sum of valid cells into pack-average single-cell voltage in Volts. */
    mean = (float)sum / ((float)count * 1000.0F); /* mean cell voltage, volts */
    bool bReseeded = false;
    /* Re-seed display SOC only on real cell-map change or long gap (> 60 s), never on Sleep cadence switch. */
    if ((lastMap != 0u) && ((cellMap != lastMap) || ((tick - lastTick) > 6000u)))
    {
        bDisplaySocInit  = false;
        u8SocRelaxDir   = 0u;
    }
    /* Re-seed filter/differentiators on warmup, gap > 2 periods, rate switch, or cell-map change
     * so entering/leaving low-power mode cannot look like a voltage slope step. */
    if (warmup == 0 || (tick - lastTick) > (2u * periodTicks) || periodTicks != lastPeriod || cellMap != lastMap)
    {
        bReseeded = true;
        /* Seed both differentiators at the real operating point after a gap, so
         * the voltage slope (charge/discharge detection) starts at zero. */
        rtDW_l.UD_DSTATE_i = mean;              /* SOC model: first differentiator state  */
        rtDW_l.UD_DSTATE = mean * 10.0F;        /* second differentiator state (x10 gain) */
        rtDW_l.Saturation = mean;               /* filter output                          */
        rtDW_l.Integrator_DSTATE = mean;        /* low-pass integrator                    */
        rtDW_l.Integrator_IC_LOADING = 0;       /* integrator already initialised         */
        rtDW_l.Integrator_PrevResetState = 0;   /* no pending reset edge                  */
        rtDW_l.Diff = 0.0F;                     /* no step                                */
        rtVxx_asw_filtered_voltage = mean;      /* chart input: filtered voltage          */
        rtVxx_asw_filtered_voltage_deri = 0.0F; /* chart input: slope 0 (no charge/load)  */
        fModelSlope = 0.0F;                     /* the model's published slope, too       */
        socBaseline = false;
        history[0] = history[1] = mean;         /* median filter history                  */
        warmup = 0;                             /* 20 readings before results count       */
    }

    /* Record diagnostic sample interval ticks and update state tracking for next call. */
    uint32_t interval = lastPeriod == 0u ? 0u : tick - lastTick;
    result->intervalTicks = interval > UINT16_MAX ? UINT16_MAX : (uint16_t)interval;
    lastTick = tick;

    lastPeriod = periodTicks;
    lastMap = cellMap;
    /* Run torn-scan guard, SkyRC charge-pause hold, or fast Sleep wakeup conditioning. */
    filtered = BmsModels_FilterVoltage(&mean, &minMv, &maxMv, periodTicks, bReseeded);
    /* Voltage-only guards: hold Discharge through flat stretches, ignore rebound and relaxation. */
    bool bGuarded = BmsModels_GuardSlope(periodTicks, bReseeded);

    /* Copy instantaneous diagnostics (unfiltered mean, median input, V003 derivative/voltage). */
    result->meanV = mean;
    result->socInputV = filtered;
    
    result->chartSlope = rtVxx_asw_filtered_voltage_deri;
    
    result->chartVoltage100uV = (uint16_t)(rtVxx_asw_filtered_voltage * 10000.0F + 0.5F);
    
    previousState = rtVnx_asw_batt_stt;
    /* Step V002 Stateflow chart (reads rtVxx_asw_filtered_voltage & rtVxx_asw_filtered_voltage_deri). */
   
    BmsChart_Step(minMv, maxMv, connected, buttonSeconds);
    if (bGuarded == true)
    {
        rtVxx_asw_filtered_voltage_deri = fModelSlope; /* the model's value again, as it published it */
    }
    /* Classify Charge->Standby transitions by slope (< -0.5 mV/s) vs flat CV dwell termination. */
    if (previousState == 3u && rtVnx_asw_batt_stt == 0u)
    {
        /* V002 can leave Charge on a falling slope or a sustained flat voltage. */
        lastChargeExit   = result->chartSlope < -0.0005F ? 2u : 1u;
        u16RelaxSteps    = (periodTicks < 100u) ? BMS_MODELS_CHG_RELAX_STEPS : 0u; /* relaxation guard */
        u32SocExitTick   = tick;
        u8SocRelaxDir    = 1u; /* post-charge: damp sudden downward voltage relaxation */
    }

    if ((previousState == 2u) && (rtVnx_asw_batt_stt == 0u))
    {
        u16ReboundSteps  = (periodTicks < 100u) ? BMS_MODELS_DSG_REBOUND_STEPS : 0u; /* rebound guard */
        u32SocExitTick   = tick;
        u8SocRelaxDir    = 2u; /* post-discharge: damp sudden upward IR rebound */
    }

    if ((rtVnx_asw_batt_stt == 2u) || (rtVnx_asw_batt_stt == 3u))
    {
        u8SocRelaxDir   = 0u;
    }
    /* Feed spike-filtered cell mean voltage into V003 SOC estimator and step it. */
    rtVxx_bsw_batt_voltage = filtered;                     /* SOC model input                  */

    rtasw_batt_soc_volt_based_est_e = 1.0F;                /* estimator enabled                */
    asw_batt_soc_vol_based_est_V003_step();                /* generated SOC step               */
    if (periodTicks >= 100u)
    {
        /* Keep V003's 10-step decimated Diff from kicking V002 IN_SLEEP (> 0.5 mV) back to Standby. */
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    fModelSlope = rtVxx_asw_filtered_voltage_deri;         /* its slope (new on its 1 s rate)  */

    /* Require 20 valid samples after reset/gap before declaring SOC ready for UI/beacons. */
    if (warmup < 20u) /* count up to 20 valid readings after a re-seed */
    {
        warmup++;
    }

    result->sampleValid = true;
    result->steps = ++validSteps;
    result->lastChargeExit = lastChargeExit;
    result->ready = (uint8_t)(warmup >= 20u);         /* SOC trusted after 20 readings  */
    result->socPercent = BmsModels_DisplaySoc(rtDW_l.soc, tick, interval);
    /* Accumulate positive SOC increments once warmup completes (for frame 0xB3 tracking). */
    if (result->ready)
    {
        if (socBaseline && result->socPercent > previousSoc)
        {
            socGained += result->socPercent - previousSoc;
        }
        previousSoc = result->socPercent;
        socBaseline = true;
        result->socGained = socGained;
    }
    /* Publish estimator state, battery chart state, and saturated total cycle count. */
    result->estimatorState = rtVnx_asw_soc_est_state; /* generated estimator state      */
   
    result->batteryState = rtVnx_asw_batt_stt;        /* generated chart state (0..12)  */
    uint32_t completed = rtVxx_asw_cycle_count >= 1.0F ? (uint32_t)rtVxx_asw_cycle_count - 1u : 0u;
   
    totalCycles = completed > UINT32_MAX - cycleBase ? UINT32_MAX : cycleBase + completed;
    result->cycleCount = (float)totalCycles;
   
    result->capacitySum = rtDW_l.Vxx_asw_capacity_sum; /* progress toward the next one  */
    result->cycleChartState = rtDW_l.is_c1_asw_batt_soc_vol_based_es;
}
