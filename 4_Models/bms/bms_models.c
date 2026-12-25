/**
 * @file  bms_models.c
 * @brief Feeds each AFE reading to the MATLAB models: the battery state chart (stt_v002)
 *        and the SOC estimator, voltage-based (soc_v003) or coulomb counting
 *        (soc_current_v001), selected by the configuration field buildMode.
 *
 * All detection and SOC tuning lives in the generated files. This wrapper only
 * validates and averages the cells, drops scans torn by charger pulses, restarts the
 * filters after a gap, adapts Sleep's slow poll, and copies the results out.
 *
 * Context: the BMS software interrupt (bms_core.c), on completion of each
 * cell burst. Target spacing is 100 ms awake and 2 s in low power.
 */
#include "bms_models.h"
#include "bms_ocv.h"
#include "bms_soc_current.h"
#include "bms_lipo.h"
#include "../generated/soc_v003/asw_batt_soc_vol_based_est_V003.h" /* SOC model API and its state */
#include <math.h>                                                  /* fabsf                       */
#include <stddef.h>                                                /* NULL                        */

/* Chart wrapper and generated chart symbols (defined in bms_chart.c). */
extern void BmsChart_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds);
extern void BmsChart_Gap(void);
extern void asw_batt_stt_machine_V002_initialize(void); /* generated chart init          */
extern boolean_T rtVbx_asw_current_based;               /* chart input: detect by current */
extern real32_T rtVxx_bsw_batt_current;                 /* chart and coulomb counter, A  */

/* SOC model inputs: declared extern by the generated code, owned here. */
real32_T rtVxx_bsw_batt_voltage;          /* filtered mean cell voltage, volts */
real32_T rtVxx_bsw_soc_steps = 1.0F;      /* time since the last reading, 0.1 s */
real32_T rtasw_batt_soc_volt_based_est_e; /* estimator enable (1.0 = run)      */

#define CHART_STANDBY   (0u)
#define CHART_CHARGE    (3u)

#define WARMUP_STEPS        (20u)    /* valid readings before the SOC is trusted                 */
#define SOC_RESTART_TICKS   (180000u) /* a gap over 30 min restarts the voltage SOC from the OCV */
#define GAP_TICKS           (100u)   /* awake: a pause up to 1 s (AFE busy or a retry) is no gap     */
#define INVALID_TICKS       (100u)   /* and the last results stay for 1 s of unusable readings       */
#define LOW_POWER_TICKS     (100u)   /* a period this long is Sleep's slow poll                  */
#define SPREAD_JUMP_MV      (80u)    /* cell spread jump of a scan torn by a charger pulse       */
#define SPREAD_STREAK       (8u)     /* a wider spread is real after 0.8 s                       */
#define SLEEP_WAKE_V        (0.008F) /* Sleep: a change of 8 mV of the mean wakes the chart ...  */
#define SLEEP_DRIFT_TICKS   (6000.0F) /* ... within about a minute: a cell recovers slower       */
#define BOOT_SOC_TRUST      (15)     /* %: a saved SOC this close to the voltage one is used at boot */
#define CHARGE_GAP_TICKS    (12000u) /* the charge of a pause up to 2 min is counted, too        */
#define CYCLE_SUMMING       (1u)     /* cycle_count chart: adding up                             */
#define CELL_IR_MAX_MOHM    (50u)    /* larger configured values are not a cell resistance       */

/* Set by the BLE task. */
static volatile bool     wantCurrentBased;
static volatile uint16_t packCapacityMah = 22000u;
static volatile uint16_t cellIrMohm;

static bool     currentBased;  /* algorithm in use                               */
static bool     lipoBased;     /* voltage mode with 4.2 V cells: bms_lipo.c      */
static uint32_t lastTick;      /* 10 ms tick of the previous reading             */
static uint32_t lastPeriod;    /* reading period (ticks) of the previous reading */
static uint16_t lastMap;       /* cell map of the previous reading               */
static uint32_t socGained;
static uint32_t cycleBase = 1u;
static volatile uint32_t totalCycles = 1u;
static volatile uint16_t cycleProgress; /* towards the next cycle, BMS_CYCLE_PROGRESS_FULL */
static uint16_t          cycleCarry;    /* to add once the cycle chart is summing        */
static float             previousAmps;  /* pack current of the previous reading          */
static volatile bool     cycleClear;    /* the count was reset over BLE                  */

/**
 * @brief Restore persisted whole charge cycle baseline from NV usage record at boot.
 *
 * @param[in] count     Saved cycle count returned by BmsUsage_SavedCycles() (from app_main.c).
 * @param[in] progress  Saved progress towards the next one, BmsUsage_SavedProgress().
 */
void BmsModels_RestoreCycles(uint32_t count, uint16_t progress)
{
    /* Anchor whole cycle accumulator and telemetry total to restored NV baseline. */
    cycleBase = count;
    totalCycles = count;
    cycleCarry = progress;
    cycleProgress = progress;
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

static uint8_t          bootSoc = 0xFFu;  /* SOC before the power cut, until the first ready result */
static volatile uint8_t readySoc = 0xFFu; /* SOC displayed now                                    */

void BmsModels_RestoreSoc(uint8_t socPercent)
{
    bootSoc = socPercent;
}

uint8_t BmsModels_ReadySoc(void)
{
    return readySoc;
}

uint16_t BmsModels_CycleProgress(void)
{
    return cycleProgress;
}

void BmsModels_ClearCycleProgress(void)
{
    cycleClear = true;
}

static BmsOcv_Curve activeCurve = BMS_OCV_LIHV;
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

void BmsModels_SetPack(bool bCurrentBased, uint16_t capacityMah, uint16_t cellIrMilliOhm)
{
    packCapacityMah  = (capacityMah < 100u) ? 100u : capacityMah;
    cellIrMohm       = (cellIrMilliOhm > CELL_IR_MAX_MOHM) ? 0u : cellIrMilliOhm;
    wantCurrentBased = bCurrentBased;
}

static uint8_t  previousSoc;
static bool     socBaseline;
static uint8_t  warmup;       /* readings since the last re-seed, saturates      */
static float    history[2];   /* the two previous mean voltages (median filter)  */
static bool     started;      /* generated models initialised                    */
#ifdef BMS_MODELS_DEBUG
static uint8_t  lastChargeExit;
static uint32_t validSteps;
#endif
static uint16_t cleanSpreadMv; /* last accepted scan                             */
static uint16_t cleanMinMv;
static uint16_t cleanMaxMv;
static float    cleanMeanV;
static uint8_t  spreadStreak;
static float    sleepAnchorV;

/** @brief Longest pause between two readings that does not restart the filters. */
static uint32_t Models_GapLimit(uint32_t periodTicks)
{
    return ((2u * periodTicks) > GAP_TICKS) ? (2u * periodTicks) : GAP_TICKS;
}

/** @brief Unusable reading: results stay ready for a second, then the warm-up starts again. */
static void Models_Invalid(uint32_t tick, uint8_t wasReady, BmsModel_Result *result)
{
    if ((lastPeriod == 0u) || ((tick - lastTick) > INVALID_TICKS))
    {
        warmup = 0u;
    }
    else
    {
        result->ready = wasReady;
    }
}

/** @brief Middle of three values: drops a single outlier. */
static float Models_Median(float a, float b, float c)
{
    if (a > b)
    {
        float swap = a;
        a = b;
        b = swap;
    }

    return (c < a) ? a : ((c > b) ? b : c);
}

/**
 * @brief Drop scans torn by a charger pulse, then take the median of three means.
 *
 * A hobby charger shares the sense wires through the balance port. A pulse during a
 * scan spreads the cells by hundreds of mV; the last clean scan stands in for it.
 */
static float Models_CleanScan(float *mean, uint16_t *minMv, uint16_t *maxMv)
{
    uint16_t spreadMv = (uint16_t)(*maxMv - *minMv);
    float    filtered;

    if ((spreadMv > (uint16_t)(cleanSpreadMv + SPREAD_JUMP_MV)) && (spreadStreak < SPREAD_STREAK))
    {
        spreadStreak++;
        *mean  = cleanMeanV;
        *minMv = cleanMinMv;
        *maxMv = cleanMaxMv;
    }
    else
    {
        spreadStreak  = 0u;
        cleanSpreadMv = spreadMv;
        cleanMeanV    = *mean;
        cleanMinMv    = *minMv;
        cleanMaxMv    = *maxMv;
    }

    filtered   = Models_Median(history[0], history[1], *mean);
    history[0] = history[1];
    history[1] = *mean;

    return filtered;
}

/**
 * @brief Step the selected SOC model on this reading.
 * @param gapTicks  Current mode: the readings paused this long before this one (0: they did not).
 */
static void Models_StepSoc(float cellV, uint32_t intervalTicks, uint32_t gapTicks, BmsSocCurrent_Out *out)
{
    float amps = rtVxx_bsw_batt_current;

    /* Voltage model: always stepped. It also filters the voltage and slope the chart uses. */
    rtVxx_bsw_batt_voltage          = cellV;
    rtasw_batt_soc_volt_based_est_e = 1.0F;
    rtVxx_bsw_soc_steps             = (float)intervalTicks * 0.1F;
    asw_batt_soc_vol_based_est_V003_step();

    if (currentBased == true)
    {
        if (gapTicks != 0u) /* nobody saw the current during the pause: the mean of before and after */
        {
            rtVxx_bsw_batt_current = 0.5F * (previousAmps + amps);
            intervalTicks          = gapTicks;
        }
        BmsSocCurrent_Step(cellV - (amps * (float)cellIrMohm * 0.001F), (float)packCapacityMah * 0.001F,
                           intervalTicks, out);
        rtVxx_bsw_batt_current = amps; /* the state chart uses it next */
        previousAmps           = amps;
        return;
    }

    out->socPercent     = rtVnx_asw_soc_percent;
    out->cycleState     = rtDW_l.is_c1_asw_batt_soc_vol_based_es;
    out->cycleCount     = rtVxx_asw_cycle_count;
    out->capacitySum    = rtDW_l.Vxx_asw_capacity_sum;
}

/**
 * @brief After a power cycle go on from the SOC that was displayed before it.
 *
 * The voltage of a pack that was just used says something else for a long time, and the display
 * would jump. If it differs by more than BOOT_SOC_TRUST the pack was charged or replaced meanwhile.
 */
static void Models_SeedSoc(BmsSocCurrent_Out *soc)
{
    int16_t apart = (int16_t)((int16_t)soc->socPercent - (int16_t)bootSoc);

    if ((bootSoc > 100u) || (apart > BOOT_SOC_TRUST) || (apart < -BOOT_SOC_TRUST))
    {
        return;
    }

    if (currentBased == true)
    {
        BmsSocCurrent_Seed(bootSoc);
    }
    else
    {
        rtDW_l.soc_out           = (float)bootSoc;
        rtDW_l.soc_hold_cont     = BMS_SOC_HOLD_STEPS;
        rtDW_l.UnitDelay_DSTATE  = bootSoc;
        rtVnx_asw_soc_percent    = bootSoc;
    }
    soc->socPercent = bootSoc;
}

/**
 * @brief Carry the cycle progress over a restart, and publish it for the NV checkpoint.
 *
 * The voltage chart counts a cycle at a sum of 50 (0.25 per SOC % change), the current model at
 * twice the pack capacity in Ah.
 */
static void Models_StepCycleProgress(BmsSocCurrent_Out *soc)
{
    float full = (currentBased == true) ? ((float)packCapacityMah * 0.002F) : 50.0F;
    float progress;

    if (cycleClear == true)
    {
        cycleClear    = false;
        cycleCarry    = 0u;
        cycleProgress = 0u;
        if (soc->cycleState == CYCLE_SUMMING)
        {
            soc->capacitySum = 0.0F;
        }
    }
    else if (soc->cycleState != CYCLE_SUMMING)
    {
        cycleProgress = cycleCarry; /* a finished cycle's sum stays until the next SOC change */
        return;
    }
    else if (cycleCarry != 0u)
    {
        soc->capacitySum += ((float)cycleCarry / (float)BMS_CYCLE_PROGRESS_FULL) * full;
        cycleCarry        = 0u;
    }
    else
    {
        progress      = ((soc->capacitySum / full) * (float)BMS_CYCLE_PROGRESS_FULL) + 0.5F;
        cycleProgress = (progress >= (float)(BMS_CYCLE_PROGRESS_FULL - 1u)) ? (uint16_t)(BMS_CYCLE_PROGRESS_FULL - 1u)
                                                                           : (uint16_t)progress;
        return;
    }

    if (soc->cycleState == CYCLE_SUMMING)
    {
        if (currentBased == true)
        {
            BmsSocCurrent_SetCapacitySum(soc->capacitySum);
        }
        else
        {
            rtDW_l.Vxx_asw_capacity_sum = soc->capacitySum;
        }
    }
}

/**
 * @brief Execute one BMS SOC/cycle/chart step using a completed BQ76952 cell reading burst.
 *
 * @param[in]  cells          16 raw AFE channel voltages in mV (from BmsAfe_Reading.channelMv).
 * @param[in]  cellMap        Bitmask of populated VC channels (0xC3FF on 12S, 0xCFFF on 14S).
 * @param[in]  tick           Current 10 ms core tick count (from bms_core.c).
 * @param[in]  periodTicks    Active sampling cadence in ticks (10 = 100 ms awake, 500 = 5 s sleep).
 * @param[in]  currentMa      Pack current in mA, + charging (current-based mode only).
 * @param[in]  connected      True while a BLE central is connected (from bms_core.c).
 * @param[in]  buttonSeconds  Debounced SW1 hold duration in whole seconds (from bms_core.c).
 * @param[out] result         Destination BmsModel_Result embedded in the AFE reading snapshot.
 */
void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, int32_t currentMa, bool connected,
                    uint16_t buttonSeconds, BmsModel_Result *result)
{
    uint16_t minMv = UINT16_MAX, maxMv = 0; /* lowest / highest used cell, mV         */
    uint32_t sum = 0;                       /* sum of used cells, mV (16 x 5500 fits) */
    uint8_t count = 0, i;                   /* used cells, channel index              */
    uint8_t wasReady;                       /* the results were ready until now       */
    float mean, filtered;                   /* mean cell voltage, after the median    */
    uint32_t interval;                      /* ticks since the previous valid reading */
    uint32_t completed;                     /* cycles the model counted since boot    */
#ifdef BMS_MODELS_DEBUG
    uint8_t previousState = 0u;
#endif
    bool lowPower = periodTicks >= LOW_POWER_TICKS;
    bool newSoc;                            /* restart the SOC from the OCV           */
    bool wakeStep = false;                  /* first awake reading after Sleep's poll */
    bool restart  = false;                  /* the filters start again on this one    */
    uint32_t gap;                           /* a pause the coulomb counter bridges    */
    BmsSocCurrent_Out soc;

    /* Reject null output buffer so SWI never dereferences invalid pointer. */
    if (result == NULL) /* nowhere to report: nothing to do */
    {
        return;
    }

    wasReady = result->ready;

    /* Preserve persistent cumulative counters in result before checking current sample validity. */
    result->socGained = socGained;
    result->cycleCount = (float)totalCycles;
    result->ready = 0; /* not ready until this reading proves valid */
    result->sampleValid = false;
#ifdef BMS_MODELS_DEBUG
    result->steps = validSteps;
    result->lastChargeExit = lastChargeExit;
#endif

    /* Reset warmup if no cells array or empty channel mask is supplied. */
    if (cells == NULL || cellMap == 0) /* no data or no cells configured */
    {
        warmup = 0; /* start the 20-sample warm-up again later */

        return;
    }

    /* Validate every populated channel and extract min, max, and sum for mean cell voltage. */
    for (i = 0; i < 16; i++) /* the 16 AFE channels */
    {
        /* Skip unpopulated BQ76952 pins (VC11..VC14 on 12S, VC13..VC14 on 14S). */
        if ((cellMap & (1u << i)) == 0u) /* channel not used on this pack */
        {
            continue;
        }

        /* Invalidate entire step on open-wire (<= 0 mV) or implausible ADC spike (> 5500 mV). */
        if (cells[i] <= 0 || cells[i] > 5500) /* open wire or implausible: do not feed the models */
        {
            Models_Invalid(tick, wasReady, result);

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

    if (!started) /* first valid reading: initialise the generated models once */
    {
        asw_batt_soc_vol_based_est_V003_initialize();
        asw_batt_stt_machine_V002_initialize();
        started = true;
    }

    mean     = (float)sum / ((float)count * 1000.0F); /* volts */
    interval = tick - lastTick;

    /* A new pack, OCV curve or algorithm starts the SOC again. A long gap restarts only the
     * voltage SOC: the coulomb counter keeps its value, and corrects itself at the next rest. */
    newSoc = (lastPeriod == 0u) || (cellMap != lastMap) || (appliedOcvEpoch != ocvEpoch) ||
             (currentBased != wantCurrentBased);
    if ((currentBased != wantCurrentBased) || ((newSoc == true) && (currentBased == true)))
    {
        currentBased = wantCurrentBased;
        cycleBase    = totalCycles; /* the model counts from 1 again: carry what it had */
        cycleCarry   = cycleProgress;
        rtDW_l.is_active_c1_asw_batt_soc_vol_b = 0U;
    }
    appliedOcvEpoch = ocvEpoch;
    lipoBased       = (currentBased == false) && (BmsOcv_FullMv() <= BMS_OCV_LIPO_FULL_MAX_MV);
    rtVbx_asw_chem_lipo = lipoBased;
    if ((newSoc == true) || (interval > SOC_RESTART_TICKS))
    {
        rtDW_l.is_active_c3_asw_batt_soc_vol_b = 0U; /* its chart starts over from the OCV */
    }

    /* Restart the filters after a gap or a change of cadence, so neither looks like a slope. */
    if ((newSoc == true) || (warmup == 0u) || (interval > Models_GapLimit(periodTicks)) || (periodTicks != lastPeriod))
    {
        history[0]    = mean;
        history[1]    = mean;
        cleanSpreadMv = (uint16_t)(maxMv - minMv);
        spreadStreak  = 0u;
        wakeStep      = (lowPower == false) && (lastPeriod >= LOW_POWER_TICKS) && (newSoc == false);
        sleepAnchorV  = (wakeStep == true) ? sleepAnchorV : mean;
        warmup        = 0u;
        socBaseline   = false;
        restart       = true;
        BmsChart_Gap();
        if (lipoBased == true) /* its chart comes before the SOC model: seed what it reads, too */
        {
            rtDW_l.UD_DSTATE_i               = mean;
            rtDW_l.UD_DSTATE                 = mean * 10.0F;
            rtDW_l.Saturation                = mean;
            rtDW_l.Integrator_DSTATE         = mean;
            rtDW_l.Integrator_IC_LOADING     = 0U;
            rtDW_l.Integrator_PrevResetState = 0;
            rtDW_l.Diff                      = 0.0F;
            rtVxx_asw_filtered_voltage       = mean;
            rtVxx_asw_filtered_voltage_deri  = 0.0F;
        }
        else
        {
            rtDW_l.Integrator_IC_LOADING = 1U;
        }
        if ((lipoBased == false) || (newSoc == true))
        {
            rtM_j->Timing.TaskCounters.TID[1] = 0U;
        }
        if (currentBased == true)
        {
            BmsSocCurrent_Restart(newSoc);
        }
    }

#ifdef BMS_MODELS_DEBUG
    result->intervalTicks = (lastPeriod == 0u) ? 0u : ((interval > UINT16_MAX) ? UINT16_MAX : (uint16_t)interval);
#endif
    gap        = ((restart == true) && (newSoc == false) && (interval <= CHARGE_GAP_TICKS)) ? interval : 0u;
    interval   = (warmup == 0u) ? periodTicks : interval; /* the voltage filters do not run across a gap */
    lastTick   = tick;
    lastPeriod = periodTicks;
    lastMap    = cellMap;

    rtVbx_asw_current_based = currentBased;
    rtVxx_bsw_batt_current  = currentBased ? ((float)currentMa * 0.001F) : 0.0F;

    if (lipoBased == true)
    {
#ifdef BMS_MODELS_DEBUG
        previousState = rtVnx_asw_batt_stt;
#endif
        filtered = BmsLipo_Step(&mean, minMv, maxMv, periodTicks, restart, connected, buttonSeconds);
    }
    else if (lowPower == true) /* Sleep's poll is too slow for the model's 1 s filter: restart it on each one */
    {
        filtered = mean;
        rtDW_l.Integrator_IC_LOADING      = 1U;
        rtM_j->Timing.TaskCounters.TID[1] = 0U;
    }
    else
    {
        filtered = Models_CleanScan(&mean, &minMv, &maxMv);
    }

    Models_StepSoc(filtered, interval, gap, &soc);
    if (newSoc == true)
    {
        Models_SeedSoc(&soc);
    }
    Models_StepCycleProgress(&soc);
    if (lipoBased == true)
    {
        BmsLipo_SocDone(periodTicks);
        wakeStep = false;
    }
    if (wakeStep == true) /* the step that ended Sleep counts as the start of the load or charge */
    {
        rtDW_l.slope_slow  = sleepAnchorV;
        rtDW_l.UD_DSTATE_i = sleepAnchorV; /* and as the drop of the load */
    }
    if ((lowPower == true) && (lipoBased == false)) /* the slope the chart wakes on: a change since Sleep began */
    {
        float moved = mean - sleepAnchorV;
        rtVxx_asw_filtered_voltage_deri = 0.0F;
        if (fabsf(moved) >= SLEEP_WAKE_V)
        {
            rtVxx_asw_filtered_voltage_deri = moved;
        }
        else
        {
            sleepAnchorV += moved * fminf(1.0F, (float)interval / SLEEP_DRIFT_TICKS);
        }
    }

    if (lipoBased == false)
    {
#ifdef BMS_MODELS_DEBUG
        previousState = rtVnx_asw_batt_stt;
#endif
        BmsChart_Step(minMv, maxMv, connected, buttonSeconds);
    }
    if (warmup < WARMUP_STEPS)
    {
        warmup++;
    }

    result->sampleValid     = true;
    result->ready           = (uint8_t)(warmup >= WARMUP_STEPS);
    result->socPercent      = soc.socPercent;
    readySoc                = (result->ready != 0u) ? soc.socPercent : 0xFFu;
    bootSoc                 = (result->ready != 0u) ? 0xFFu : bootSoc; /* used up */
    result->batteryState    = rtVnx_asw_batt_stt;
    result->capacitySum     = soc.capacitySum;
    result->cycleChartState = soc.cycleState;
#ifdef BMS_MODELS_DEBUG
    if ((previousState == CHART_CHARGE) && (rtVnx_asw_batt_stt == CHART_STANDBY))
    {
        lastChargeExit = (rtVxx_asw_filtered_voltage_deri < -0.0001F) ? 2u : 1u; /* fell, or went flat */
    }
    result->meanV             = mean;
    result->socInputV         = filtered;
    result->chartSlope        = rtVxx_asw_filtered_voltage_deri;
    result->chartVoltage100uV = (uint16_t)(rtVxx_asw_filtered_voltage * 10000.0F + 0.5F);
    result->steps             = ++validSteps;
    result->lastChargeExit    = lastChargeExit;
    result->estimatorState    = rtVnx_asw_soc_est_state;
#endif

    if (result->ready != 0u) /* positive SOC changes since boot (frame 0xB3) */
    {
        if (socBaseline && (soc.socPercent > previousSoc))
        {
            socGained += soc.socPercent - previousSoc;
        }
        previousSoc       = soc.socPercent;
        socBaseline       = true;
        result->socGained = socGained;
    }

    completed   = (soc.cycleCount >= 1.0F) ? ((uint32_t)soc.cycleCount - 1u) : 0u;
    totalCycles = (completed > (UINT32_MAX - cycleBase)) ? UINT32_MAX : (cycleBase + completed);
    result->cycleCount = (float)totalCycles;
}
