/**
 * @file  bms_lipo.c
 * @brief State detection of 4.2 V cells (LiPo), as released on VWL_VTG_Prod.
 *
 * The guards here are those of that branch, unchanged. They condition the voltage and the slope
 * for the original MATLAB conditions of the chart, which the generated files keep beside the
 * LiHV ones (HAND EDITS, rtVbx_asw_chem_lipo). Used in voltage mode only: with buildMode 2 the
 * chart follows the current, whatever the chemistry.
 */
#include "bms_lipo.h"

#include <math.h>
#include <stddef.h>

#include "bms_models.h"
#include "../generated/soc_v003/asw_batt_soc_vol_based_est_V003.h"

extern void BmsChart_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds);

static float history[2]; /* the last two pack means, V */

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

/* SkyRC torn-scan guard, charge pause ride-through, and Sleep wakeup states. */
#define LIPO_SPREAD_JUMP_MV   (80u)     /* sudden 1-scan delta jump blocked as pulse glitch */
#define LIPO_SPREAD_STREAK    (8u)      /* accept persistent spread after 800 ms            */
#define LIPO_CHG_DROP_V       (0.0003F) /* clamp drops > 0.3 mV below peak (< -0.5 mV/s)   */
#define LIPO_CHG_HOLD_STEPS   (50u)     /* bridge charger/balance pauses up to 5.0 s        */
#define LIPO_SLEEP_WAKE_STEPV (0.010F)  /* 10 mV shift in Sleep triggers fast wake          */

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
 *      pause clamp in Lipo_FilterVoltage letting go) is held up to 5 s;
 *      a charger removed drops far more and still exits at once. Above
 *      4.19 V the chart's own CV termination decides flat stretches.
 */
#define LIPO_DSG_RISE_STEPS   (20u)      /* 2 s of rise before leaving Discharge        */
#define LIPO_DSG_FLAT_STEPS   (150u)     /* 15 s flat hold (+10 s chart exit = 25 s)    */
#define LIPO_DSG_HOLD_SLOPE   (-0.0002F) /* V/s: resets the chart's exit counter only   */
#define LIPO_DSG_REBOUND_STEPS (600u)    /* 60 s: no Charge from post-load rebound      */
#define LIPO_CHG_RELAX_STEPS  (250u)     /* 25 s: no Discharge from post-charge relaxing */
#define LIPO_CHG_FLAT_STEPS   (600u)     /* 60 s window for a slow charge to rise ...   */
#define LIPO_CHG_RISE_V       (0.001F)   /* ... 1 mV (0.017 mV/s) in filtered voltage   */
#define LIPO_CHG_HOLD_SLOPE   (0.0002F)  /* V/s: resets the chart's exit counter only   */
#define LIPO_CHG_CV_V         (4.19F)    /* the chart's own CV-termination voltage      */
#define LIPO_CHG_DIP_V        (0.003F)   /* a fall under 3 mV from the peak is a dip ... */
#define LIPO_CHG_FALL_STEPS   (50u)      /* ... held for at most 5 s                     */

static uint8_t  u8DsgRiseSteps;    /* consecutive rising readings while in Discharge   */
static uint8_t  u8DsgFlatSteps;    /* consecutive flat readings while in Discharge     */
static uint16_t u16ChgFlatSteps;   /* flat readings in Charge since the last 1 mV rise */
static float    fChgAnchorV;       /* filtered voltage at the last rise in Charge      */
static float    fChgPeakV;         /* highest filtered voltage in this Charge          */
static uint8_t  u8ChgFallSteps;    /* consecutive held falling readings in Charge      */
static uint16_t u16ReboundSteps;   /* readings left in the post-discharge guard        */
static uint16_t u16RelaxSteps;     /* readings left in the post-charge guard           */
/* The SOC model's own slope output. It publishes rtVxx_asw_filtered_voltage_deri
 * only on its 1 s sub-rate and the chart reads the held value in between, so the
 * guarded value is written just for the chart step and the model's value is put
 * back afterwards: the guard never reads its own output. */
static float    fModelSlope;

/**
 * @brief Restart the Charge guard at the present filtered voltage (outside Charge, or after a re-seed).
 */
static void Lipo_ResetChargeGuard(void)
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
static float Lipo_GuardCharge(float fSlope)
{
    float fV   = rtVxx_asw_filtered_voltage;
    float fOut = fSlope;

    fChgPeakV = (fV > fChgPeakV) ? fV : fChgPeakV;

    if (fSlope < -0.0005F) /* the chart would leave at once */
    {
        if (((fChgPeakV - fV) < LIPO_CHG_DIP_V) && (u8ChgFallSteps < LIPO_CHG_FALL_STEPS))
        {
            u8ChgFallSteps++;
            fOut = LIPO_CHG_HOLD_SLOPE;
        }

        return fOut;
    }

    u8ChgFallSteps = 0u;

    if ((fV >= (fChgAnchorV + LIPO_CHG_RISE_V)) || (fV > LIPO_CHG_CV_V))
    {
        u16ChgFlatSteps = 0u; /* 1 mV up within the window, or in CV: the chart decides */
        fChgAnchorV     = fV;
    }
    else if (u16ChgFlatSteps < LIPO_CHG_FLAT_STEPS)
    {
        u16ChgFlatSteps++; /* no 1 mV rise yet: hold while the window runs */
        fOut = (fSlope < LIPO_CHG_HOLD_SLOPE) ? LIPO_CHG_HOLD_SLOPE : fSlope;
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
static bool Lipo_GuardSlope(uint32_t u32PeriodTicks, bool bReseeded)
{
    float fSlope = fModelSlope;

    if ((bReseeded == true) || (u32PeriodTicks >= 100u))
    {
        u8DsgRiseSteps  = 0u;
        u8DsgFlatSteps  = 0u;
        u16ReboundSteps = 0u;
        u16RelaxSteps   = 0u;
        Lipo_ResetChargeGuard();

        return false; /* Sleep cadence keeps its own wake logic; a re-seed starts flat */
    }

    if (rtVnx_asw_batt_stt == 3u) /* CHARGE */
    {
        fSlope = Lipo_GuardCharge(fSlope);
    }
    else
    {
        Lipo_ResetChargeGuard(); /* Charge starts from the voltage it enters at */
    }

    if (rtVnx_asw_batt_stt == 2u) /* DISCHARGE */
    {
        if (fSlope > 0.0005F) /* the chart would leave at once */
        {
            u8DsgFlatSteps = 0u;
            if (u8DsgRiseSteps < LIPO_DSG_RISE_STEPS)
            {
                u8DsgRiseSteps++;
                fSlope = LIPO_DSG_HOLD_SLOPE;
            }
        }
        else if (fSlope > -0.0001F) /* the chart's exit counter would count */
        {
            u8DsgRiseSteps = 0u;
            if (u8DsgFlatSteps < LIPO_DSG_FLAT_STEPS)
            {
                u8DsgFlatSteps++;
                fSlope = LIPO_DSG_HOLD_SLOPE;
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
static float Lipo_FilterVoltage(float *pfMean, uint16_t *pu16MinMv, uint16_t *pu16MaxMv,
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
            (u16SpreadMv > (uint16_t)(u16CleanSpreadMv + LIPO_SPREAD_JUMP_MV)) &&
            (u8SpreadStreak < LIPO_SPREAD_STREAK))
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
            if ((fFiltered < (fChargeFilterV - LIPO_CHG_DROP_V)) &&
                (u8ChargeDropHold < LIPO_CHG_HOLD_STEPS))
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
             (fabsf(*pfMean - fSleepAnchorV) >= LIPO_SLEEP_WAKE_STEPV))
    {
        rtVxx_asw_filtered_voltage_deri = *pfMean - fSleepAnchorV;
    }
    else
    {
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }

    return *pfMean;
}

float BmsLipo_Step(float *pfMean, uint16_t u16MinMv, uint16_t u16MaxMv, uint32_t u32PeriodTicks, bool bReseeded,
                   bool bConnected, uint16_t u16ButtonS)
{
    uint8_t u8Previous = rtVnx_asw_batt_stt;
    float   fFiltered;
    bool    bGuarded;

    if (bReseeded == true)
    {
        history[0]  = *pfMean;
        history[1]  = *pfMean;
        fModelSlope = 0.0F;
    }
    fFiltered = Lipo_FilterVoltage(pfMean, &u16MinMv, &u16MaxMv, u32PeriodTicks, bReseeded);
    bGuarded  = Lipo_GuardSlope(u32PeriodTicks, bReseeded);
    BmsChart_Step(u16MinMv, u16MaxMv, bConnected, u16ButtonS);
    if (bGuarded == true)
    {
        rtVxx_asw_filtered_voltage_deri = fModelSlope; /* the model's value again, as it published it */
    }

    if ((u8Previous == 3u) && (rtVnx_asw_batt_stt == 0u))
    {
        u16RelaxSteps = (u32PeriodTicks < 100u) ? LIPO_CHG_RELAX_STEPS : 0u; /* relaxation guard */
    }
    if ((u8Previous == 2u) && (rtVnx_asw_batt_stt == 0u))
    {
        u16ReboundSteps = (u32PeriodTicks < 100u) ? LIPO_DSG_REBOUND_STEPS : 0u; /* rebound guard */
    }

    return fFiltered;
}

void BmsLipo_SocDone(uint32_t u32PeriodTicks)
{
    if (u32PeriodTicks >= 100u)
    {
        /* Keep the 1 s difference from kicking the chart out of Sleep (> 0.5 mV). */
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    fModelSlope = rtVxx_asw_filtered_voltage_deri; /* its slope (new on its 1 s rate) */
}
