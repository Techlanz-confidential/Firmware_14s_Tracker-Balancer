/**
 * @file  bms_lipo.c
 * @brief State detection of 4.2 V cells (LiPo), as released on VWL_VTG_Prod.
 *
 * The guards here are those of that branch, unchanged. They condition the voltage and the slope
 * for the original MATLAB conditions of the chart, which the generated files keep beside the
 * LiHV ones (HAND EDITS, rtVbx_asw_chem_lipo). Used by the voltage build only: in the
 * current build the chart follows the current, whatever the chemistry.
 *
 *   BmsLipo_Step() (voltage build, 4.2 V cells)
 *        |
 *   Lipo_FilterVoltage(): drop torn scans, median of three, bridge short charger pauses
 *        |
 *   Lipo_GuardSlope(): hide from the chart what is no charge or load
 *        |   Charge: a dip under 3 mV for up to 5 s, a flat minute that still rises 1 mV
 *        |   Discharge: a rise under 2 s, flat for under 15 s
 *        |   60 s after Discharge: the rebound;  25 s after Charge: the relaxation
 *        |
 *   BmsChart_Step() with the guarded slope --> the slope of the SOC model is put back afterwards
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

static bool cleanBase;
static uint16_t cleanSpreadMv;
static float cleanMeanV;
static uint16_t cleanMinMv;
static uint16_t cleanMaxMv;
static uint8_t spreadStreak;
static float chargeFilterV;
static uint8_t chargeDropHold;
static bool sleepAnchor;
static float sleepAnchorV;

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
#define LIPO_DSG_RISE_STEPS    (20u)      /* 2 s of rise before leaving Discharge        */
#define LIPO_DSG_FLAT_STEPS    (150u)     /* 15 s flat hold (+10 s chart exit = 25 s)    */
#define LIPO_DSG_HOLD_SLOPE    (-0.0002F) /* V/s: resets the chart's exit counter only   */
#define LIPO_DSG_REBOUND_STEPS (600u)     /* 60 s: no Charge from post-load rebound      */
#define LIPO_CHG_RELAX_STEPS   (250u)     /* 25 s: no Discharge from post-charge relaxing */
#define LIPO_CHG_FLAT_STEPS    (600u)     /* 60 s window for a slow charge to rise ...   */
#define LIPO_CHG_RISE_V        (0.001F)   /* ... 1 mV (0.017 mV/s) in filtered voltage   */
#define LIPO_CHG_HOLD_SLOPE    (0.0002F)  /* V/s: resets the chart's exit counter only   */
#define LIPO_CHG_CV_V          (4.19F)    /* the chart's own CV-termination voltage      */
#define LIPO_CHG_DIP_V         (0.003F)   /* a fall under 3 mV from the peak is a dip ... */
#define LIPO_CHG_FALL_STEPS    (50u)      /* ... held for at most 5 s                     */

static uint8_t dsgRiseSteps;  /* consecutive rising readings while in Discharge   */
static uint8_t dsgFlatSteps;  /* consecutive flat readings while in Discharge     */
static uint16_t chgFlatSteps; /* flat readings in Charge since the last 1 mV rise */
static float chgAnchorV;      /* filtered voltage at the last rise in Charge      */
static float chgPeakV;        /* highest filtered voltage in this Charge          */
static uint8_t chgFallSteps;  /* consecutive held falling readings in Charge      */
static uint16_t reboundSteps; /* readings left in the post-discharge guard        */
static uint16_t relaxSteps;   /* readings left in the post-charge guard           */
/* The SOC model's own slope output. It publishes rtVxx_asw_filtered_voltage_deri
 * only on its 1 s sub-rate and the chart reads the held value in between, so the
 * guarded value is written just for the chart step and the model's value is put
 * back afterwards: the guard never reads its own output. */
static float modelSlope;

/**
 * @brief Restart the Charge guard at the present filtered voltage (outside Charge, or after a re-seed).
 */
static void Lipo_ResetChargeGuard(void)
{
    chgFlatSteps = 0u;
    chgFallSteps = 0u;
    chgAnchorV = rtVxx_asw_filtered_voltage;
    chgPeakV = rtVxx_asw_filtered_voltage;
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
 * @param[in] slope  The model's slope for this step, V/s.
 *
 * @return The slope the chart sees this step.
 */
static float Lipo_GuardCharge(float slope)
{
    float v = rtVxx_asw_filtered_voltage;
    float out = slope;

    chgPeakV = (v > chgPeakV) ? v : chgPeakV;

    if (slope < -0.0005F) /* the chart would leave at once */
    {
        if (((chgPeakV - v) < LIPO_CHG_DIP_V) && (chgFallSteps < LIPO_CHG_FALL_STEPS))
        {
            chgFallSteps++;
            out = LIPO_CHG_HOLD_SLOPE;
        }

        return out;
    }

    chgFallSteps = 0u;

    if ((v >= (chgAnchorV + LIPO_CHG_RISE_V)) || (v > LIPO_CHG_CV_V))
    {
        chgFlatSteps = 0u; /* 1 mV up within the window, or in CV: the chart decides */
        chgAnchorV = v;
    }
    else if (chgFlatSteps < LIPO_CHG_FLAT_STEPS)
    {
        chgFlatSteps++; /* no 1 mV rise yet: hold while the window runs */
        out = (slope < LIPO_CHG_HOLD_SLOPE) ? LIPO_CHG_HOLD_SLOPE : slope;
    }
    else
    {
        /* A minute with no 1 mV rise: not charging. A noisy positive slope would keep
         * resetting the chart's 10 s flat counter, so it sees at most a flat slope. */
        out = (slope > 0.0F) ? 0.0F : slope;
    }

    return out;
}

/**
 * @brief Condition the chart's slope input against flat-discharge drop-outs and rebound/relaxation (see above).
 *
 * SWI context only, like all model state here. Awake cadence only: Sleep keeps its own wake logic.
 *
 * @param[in] periodTicks  Reading cadence (10 awake).
 * @param[in] reseeded       True after a gap or rate switch: all guards restart.
 *
 * @return true if the chart input was replaced (the caller restores modelSlope after the chart step).
 */
static bool Lipo_GuardSlope(uint32_t periodTicks, bool reseeded)
{
    float slope = modelSlope;

    if ((reseeded == true) || (periodTicks >= 100u))
    {
        dsgRiseSteps = 0u;
        dsgFlatSteps = 0u;
        reboundSteps = 0u;
        relaxSteps = 0u;
        Lipo_ResetChargeGuard();

        return false; /* Sleep cadence keeps its own wake logic; a re-seed starts flat */
    }

    if (rtVnx_asw_batt_stt == 3u) /* CHARGE */
    {
        slope = Lipo_GuardCharge(slope);
    }
    else
    {
        Lipo_ResetChargeGuard(); /* Charge starts from the voltage it enters at */
    }

    if (rtVnx_asw_batt_stt == 2u) /* DISCHARGE */
    {
        if (slope > 0.0005F) /* the chart would leave at once */
        {
            dsgFlatSteps = 0u;
            if (dsgRiseSteps < LIPO_DSG_RISE_STEPS)
            {
                dsgRiseSteps++;
                slope = LIPO_DSG_HOLD_SLOPE;
            }
        }
        else if (slope > -0.0001F) /* the chart's exit counter would count */
        {
            dsgRiseSteps = 0u;
            if (dsgFlatSteps < LIPO_DSG_FLAT_STEPS)
            {
                dsgFlatSteps++;
                slope = LIPO_DSG_HOLD_SLOPE;
            }
        }
        else /* clearly falling: discharge confirmed */
        {
            dsgRiseSteps = 0u;
            dsgFlatSteps = 0u;
        }
    }
    else
    {
        dsgRiseSteps = 0u;
        dsgFlatSteps = 0u;

        if (rtVnx_asw_batt_stt == 0u) /* STANDBY: the guards after a load or a charge */
        {
            if ((reboundSteps > 0u) && (slope > 0.0F))
            {
                slope = 0.0F; /* rebound after a load is not charging */
            }

            if ((relaxSteps > 0u) && (slope < 0.0F))
            {
                slope = 0.0F; /* relaxation after a charge is not a load */
            }
        }
    }

    if (reboundSteps > 0u)
    {
        reboundSteps--;
    }

    if (relaxSteps > 0u)
    {
        relaxSteps--;
    }

    rtVxx_asw_filtered_voltage_deri = slope; /* this chart step only */

    return true;
}

/**
 * @brief Guard against charger-pulse torn AFE scans, apply charge pause hold, and accelerate Sleep wake.
 *
 * @param[in,out] mean          Pack-mean single-cell voltage (V); replaced with clean hold on torn scans.
 * @param[in,out] minMv       Lowest cell voltage (mV) passed to V002 chart.
 * @param[in,out] maxMv       Highest cell voltage (mV) passed to V002 chart.
 * @param[in]     periodTicks  Active cadence in 10 ms ticks (10 = awake, 200/500 = Sleep).
 * @param[in]     reseeded       True if models were re-seeded on this step.
 *
 * @return Conditioned cell mean voltage (V) fed into V003 SOC/slope estimator.
 */
static float Lipo_FilterVoltage(float *mean, uint16_t *minMv, uint16_t *maxMv, uint32_t periodTicks, bool reseeded)
{
    uint16_t spreadMv = (uint16_t)(*maxMv - *minMv);
    float filtered;

    if (reseeded == true)
    {
        /* Reset torn-scan, charge-hold, and Sleep baseline trackers after gaps or rate switches. */
        cleanBase = false;
        spreadStreak = 0u;
        chargeDropHold = 0u;
        chargeFilterV = *mean;
        sleepAnchor = false;
    }

    if (periodTicks < 100u)
    {
        /* Awake mode (100 ms): reject isolated scans whose spread suddenly jumps >= 150 mV (SkyRC pulse skew). */
        if ((cleanBase == true) && (spreadMv > (uint16_t)(cleanSpreadMv + LIPO_SPREAD_JUMP_MV)) &&
            (spreadStreak < LIPO_SPREAD_STREAK))
        {
            spreadStreak++;
            *mean = cleanMeanV;
            *minMv = cleanMinMv;
            *maxMv = cleanMaxMv;
        }
        else
        {
            cleanBase = true;
            cleanSpreadMv = spreadMv;
            cleanMeanV = *mean;
            cleanMinMv = *minMv;
            cleanMaxMv = *maxMv;
            spreadStreak = 0u;
        }

        sleepAnchor = false;
        filtered = median(history[0], history[1], *mean);
        history[0] = history[1];
        history[1] = *mean;

        if (rtVnx_asw_batt_stt == 3u)
        {
            /* While charging, ride through transient SkyRC PWM/balance pauses up to 5.0 s
             * so torn-scan dips > 0.3 mV never trip V002's zero-debounce -0.5 mV/s cutoff. */
            if ((filtered < (chargeFilterV - LIPO_CHG_DROP_V)) && (chargeDropHold < LIPO_CHG_HOLD_STEPS))
            {
                chargeDropHold++;
                filtered = chargeFilterV;
            }
            else
            {
                chargeDropHold = 0u;
                chargeFilterV = filtered;
            }
        }
        else
        {
            chargeDropHold = 0u;
            chargeFilterV = filtered;
        }

        return filtered;
    }

    /* Low-power Sleep mode: bypass 3-sample median lag and wake immediately on >= 10 mV shift
     * instead of waiting up to 10 slow polls for V003's TID[1] derivative timer. */
    chargeDropHold = 0u;
    history[0] = *mean;
    history[1] = *mean;
    chargeFilterV = *mean;

    if (sleepAnchor == false)
    {
        sleepAnchorV = *mean;
        sleepAnchor = true;
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    else if (((rtVnx_asw_batt_stt == 11u) || (rtVnx_asw_batt_stt == 12u)) &&
             (fabsf(*mean - sleepAnchorV) >= LIPO_SLEEP_WAKE_STEPV))
    {
        rtVxx_asw_filtered_voltage_deri = *mean - sleepAnchorV;
    }
    else
    {
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }

    return *mean;
}

float BmsLipo_Step(float *mean, uint16_t minMv, uint16_t maxMv, uint32_t periodTicks, bool reseeded, bool connected,
                   uint16_t buttonS)
{
    uint8_t previous = rtVnx_asw_batt_stt;
    float filtered;
    bool guarded;

    if (reseeded == true)
    {
        history[0] = *mean;
        history[1] = *mean;
        modelSlope = 0.0F;
    }
    filtered = Lipo_FilterVoltage(mean, &minMv, &maxMv, periodTicks, reseeded);
    guarded = Lipo_GuardSlope(periodTicks, reseeded);
    BmsChart_Step(minMv, maxMv, connected, buttonS);
    if (guarded == true)
    {
        rtVxx_asw_filtered_voltage_deri = modelSlope; /* the model's value again, as it published it */
    }

    if ((previous == 3u) && (rtVnx_asw_batt_stt == 0u))
    {
        relaxSteps = (periodTicks < 100u) ? LIPO_CHG_RELAX_STEPS : 0u; /* relaxation guard */
    }
    if ((previous == 2u) && (rtVnx_asw_batt_stt == 0u))
    {
        reboundSteps = (periodTicks < 100u) ? LIPO_DSG_REBOUND_STEPS : 0u; /* rebound guard */
    }

    return filtered;
}

void BmsLipo_SocDone(uint32_t periodTicks)
{
    if (periodTicks >= 100u)
    {
        /* Keep the 1 s difference from kicking the chart out of Sleep (> 0.5 mV). */
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    modelSlope = rtVxx_asw_filtered_voltage_deri; /* its slope (new on its 1 s rate) */
}
