/**
 * @file  bms_models.c
 * @brief Interface between the battery measurements and the MATLAB models: the battery state chart
 *        (stt_v002) and the SOC estimator, voltage based (soc_v003) or coulomb counting (soc_current_v001).
 *        BMS_BUILD_MODE in 1_Init/bms_build_config.h picks the estimator; the other one is not in the image.
 *
 * All detection and SOC tuning lives in the generated files (their HAND EDITS blocks). This file only checks
 * and converts the measurements, restarts the filters after a pause, and copies the results out.
 *
 *   BmsCore: a cell reading is complete (100 ms awake, 2 s in Sleep), core SWI
 *                       |
 *               BmsModels_Step()
 *                       |
 *         Models_ReadCells(): every used cell 1..5500 mV?
 *              |                          |
 *              No                        Yes
 *              |                          |
 *      keep the last results     New pack, new curve or a pause?
 *      for 1 s, then not ready       | yes: restart the filters (and the SOC)
 *                                    |
 *              +---------------------+---------------------+
 *              | voltage build                             | current build
 *              |                                           |
 *      LiPo or LiHV cells?                          drop torn scans (Models_CleanScan)
 *        |              |                                  |
 *      BmsLipo_Step   Models_CleanScan              BmsSocCurrent_Step: Ah counted from
 *      (filter+chart)   |                           the current, corrected by the OCV
 *        |              |                                  |
 *      SOC from the OCV curve (soc_v003)                   |
 *        |              |                                  |
 *        |      Voltage_SleepSlope                         |
 *        |              |                                  |
 *        |         BmsChart_Step: Standby, Discharge, Charge, Sleep ...
 *        +--------------+-----------------------+----------+
 *                                               |
 *                      Models_Publish(): state, SOC, cycles, ready -> BmsModel_Result
 *                                               |
 *                   the published AFE reading -> telemetry, advertising, display, fault log
 *
 * Context: everything here runs in the core SWI, except the functions marked "BLE task", which only read
 * or write single variables that the SWI takes over at the next step.
 */
#include "bms_models.h"
#include "bms_ocv.h"
#include "bms_soc_current.h"
#include "bms_lipo.h"
#include "1_Init/bms_build_config.h"
#include "../generated/soc_v003/asw_batt_soc_vol_based_est_V003.h" /* voltage SOC model and its state */
#include <math.h>                                                  /* fabsf, fminf                    */
#include <stddef.h>                                                /* NULL                            */

/* Chart wrapper and generated chart symbols (defined in bms_chart.c). */
extern void BmsChart_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds);
extern void BmsChart_Gap(void);
extern void asw_batt_stt_machine_V002_initialize(void);
extern real32_T rtVxx_bsw_batt_current; /* chart and coulomb counter input: A, + charging */

/* Inputs of the voltage SOC model: the generated code only declares them. */
real32_T rtVxx_bsw_batt_voltage;          /* filtered mean cell voltage, V                           */
real32_T rtVxx_bsw_soc_steps = 1.0F;      /* time since the last reading, in steps of 0.1 s          */
real32_T rtasw_batt_soc_volt_based_est_e; /* estimator enable (1.0 = run)                            */
boolean_T rtVbx_asw_chem_lipo;            /* 4.2 V cells: the original detection (chart input, too)  */

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

/* All times in 10 ms core ticks unless the name says otherwise. */
#define CHART_STANDBY (0u)
#define CHART_CHARGE  (3u)

#define CELL_MAX_MV       (5500)    /* over this no cell voltage: the AFE's range ends at 5.5 V        */
#define WARMUP_STEPS      (20u)     /* valid readings (2 s) before the SOC is trusted                  */
#define SOC_RESTART_TICKS (180000u) /* a pause over 30 min restarts the voltage SOC from the OCV       */
#define GAP_TICKS         (100u)    /* awake: a pause up to 1 s (AFE busy or a retry) is no gap        */
#define INVALID_TICKS     (100u)    /* and the last results stay for 1 s of unusable readings          */
#define LOW_POWER_TICKS   (100u)    /* a reading period this long is Sleep's slow poll                 */
#define SPREAD_JUMP_MV    (80u)     /* cell spread jump of a scan torn by a charger pulse              */
#define SPREAD_STREAK     (8u)      /* a wider spread is real after 0.8 s                              */
#define SLEEP_WAKE_V      (0.008F)  /* Sleep: a change of 8 mV of the mean wakes the chart ...         */
#define SLEEP_DRIFT_TICKS (6000.0F) /* ... within about a minute: a cell recovers slower               */
#define BOOT_SOC_TRUST    (15)      /* %: a saved SOC this close to the model's is used at boot        */
#define CHARGE_GAP_TICKS  (12000u)  /* coulomb counter: the charge of a pause up to 2 min counts, too  */
#define CYCLE_SUMMING     (1u)      /* cycle_count chart: adding up                                    */
#define CELL_IR_MAX_MOHM  (50u)     /* larger configured values are not a cell resistance              */
#define CYCLE_SUM_VOLTAGE (50.0F)   /* the voltage chart's sum for a cycle: 0.25 per SOC % change       */
#define MIN_CAPACITY_MAH  (100u)

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

/** One checked scan of the cells. */
typedef struct
{
    uint16_t minMv; /* lowest used cell   */
    uint16_t maxMv; /* highest used cell  */
    float meanV;    /* mean of used cells */
} CellScan;

/* Written by the BLE task, read by the SWI (single aligned writes). */
static volatile uint16_t packCapacityMah = 22000u;
static volatile uint16_t cellIrMohm;
static volatile uint32_t ocvEpoch; /* counts changes of the OCV curve                       */
static volatile bool cycleClear;   /* the cycle count was reset over BLE                    */
static BmsOcv_Curve activeCurve = BMS_OCV_LIHV;

/* Written by the SWI, read by the BLE task. */
static volatile uint32_t totalCycles = 1u;
static volatile uint16_t cycleProgress;   /* towards the next cycle, of BMS_CYCLE_PROGRESS_FULL */
static volatile uint8_t readySoc = 0xFFu; /* the SOC displayed now, 0xFF: none                  */

/* The previous reading. */
static uint32_t lastTick;
static uint32_t lastPeriod; /* 0: no valid reading yet */
static uint16_t lastMap;
static uint32_t appliedOcvEpoch;
static uint8_t warmup; /* readings since the last restart, saturates */
static bool started;   /* generated models initialised               */

/* Scan filter: the median of three means, and the last clean scan. */
static float history[2];
static CellScan cleanScan;
static uint16_t cleanSpreadMv;
static uint8_t spreadStreak;

/* SOC over a power cycle, and the cycle count. */
static uint8_t bootSoc = 0xFFu; /* SOC before the power cut, until the first ready result */
static uint8_t previousSoc;
static bool socBaseline; /* previousSoc is valid                                       */
static uint32_t socGained;
static uint32_t cycleBase = 1u; /* cycles before the model started to count               */
static uint16_t cycleCarry;     /* progress to add once the cycle chart is summing        */

/* Voltage build. */
static bool lipoBased;     /* 4.2 V cells: bms_lipo.c                       */
static float sleepAnchorV; /* the voltage Sleep began with, follows slowly  */

/* Current build. */
static float previousAmps; /* pack current of the previous reading */

#ifdef BMS_MODELS_DEBUG
extern uint8_t rtVnx_soccur_est_state;
static uint8_t lastChargeExit;
static uint32_t validSteps;
#endif

/*============================================================================*/
/*                          SETTINGS AND RESULTS (BLE task)                   */
/*============================================================================*/

/** @brief Boot: the cycle count and the progress towards the next one, from the usage record in flash. */
void BmsModels_RestoreCycles(uint32_t count, uint16_t progress)
{
    cycleBase = count;
    totalCycles = count;
    cycleCarry = progress;
    cycleProgress = progress;
}

uint32_t BmsModels_TotalCycles(void)
{
    return totalCycles;
}

uint16_t BmsModels_CycleProgress(void)
{
    return cycleProgress;
}

void BmsModels_ClearCycleProgress(void)
{
    cycleClear = true;
}

void BmsModels_RestoreSoc(uint8_t socPercent)
{
    bootSoc = socPercent;
}

uint8_t BmsModels_ReadySoc(void)
{
    return readySoc;
}

void BmsModels_SetChemistry(const char *chemistry)
{
    BmsOcv_Curve nextCurve = BmsOcv_SetChemistry(chemistry);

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

void BmsModels_SetPack(uint16_t capacityMah, uint16_t cellIrMilliOhm)
{
    packCapacityMah = (capacityMah < MIN_CAPACITY_MAH) ? MIN_CAPACITY_MAH : capacityMah;
    cellIrMohm = (cellIrMilliOhm > CELL_IR_MAX_MOHM) ? 0u : cellIrMilliOhm;
}

/*============================================================================*/
/*                              CELL READINGS                                 */
/*============================================================================*/

/**
 * @brief Check the used channels and find their minimum, maximum and mean.
 * @return false if a used cell reads 0 mV or less (open wire) or over 5.5 V: the scan must not reach the models.
 */
static bool Models_ReadCells(const int16_t cells[16], uint16_t cellMap, CellScan *scan)
{
    uint32_t sumMv = 0u; /* 16 x 5500 fits */
    uint8_t count = 0u;
    uint8_t channel;

    scan->minMv = UINT16_MAX;
    scan->maxMv = 0u;

    for (channel = 0u; channel < 16u; channel++)
    {
        uint16_t mv;

        if ((cellMap & (1u << channel)) == 0u) /* not used on this pack (VC11..VC14 on 12S) */
        {
            continue;
        }
        if ((cells[channel] <= 0) || (cells[channel] > CELL_MAX_MV))
        {
            return false;
        }

        mv = (uint16_t)cells[channel];
        scan->minMv = (mv < scan->minMv) ? mv : scan->minMv;
        scan->maxMv = (mv > scan->maxMv) ? mv : scan->maxMv;
        sumMv += mv;
        count++;
    }

    scan->meanV = (float)sumMv / ((float)count * 1000.0F);
    return true;
}

/** @brief Unusable reading: the results stay ready for a second, then the warm-up starts again. */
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

/** @brief Longest pause between two readings that does not restart the filters. */
static uint32_t Models_GapLimit(uint32_t periodTicks)
{
    return ((2u * periodTicks) > GAP_TICKS) ? (2u * periodTicks) : GAP_TICKS;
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
 * @brief Replace a scan torn by a charger pulse by the last clean one; return the median of three means.
 *
 * A hobby charger shares the sense wires through the balance port. A pulse during a scan spreads the
 * cells by hundreds of mV. Example: a spread of 12 mV, then 312 mV: over 12 + 80, so the scan is replaced;
 * if it stays that wide for 8 scans (0.8 s) it is real and accepted.
 */
static float Models_CleanScan(CellScan *scan)
{
    uint16_t spreadMv = (uint16_t)(scan->maxMv - scan->minMv);
    float filtered;

    if ((spreadMv > (uint16_t)(cleanSpreadMv + SPREAD_JUMP_MV)) && (spreadStreak < SPREAD_STREAK))
    {
        spreadStreak++;
        *scan = cleanScan;
    }
    else
    {
        spreadStreak = 0u;
        cleanSpreadMv = spreadMv;
        cleanScan = *scan;
    }

    filtered = Models_Median(history[0], history[1], scan->meanV);
    history[0] = history[1];
    history[1] = scan->meanV;

    return filtered;
}

/** @brief Start the scan filter again at this scan. */
static void Models_RestartFilters(const CellScan *scan)
{
    history[0] = scan->meanV;
    history[1] = scan->meanV;
    cleanSpreadMv = (uint16_t)(scan->maxMv - scan->minMv);
    spreadStreak = 0u;
    warmup = 0u;
    socBaseline = false;
}

/*============================================================================*/
/*              VOLTAGE BUILD: wrappers around soc_v003                       */
/*============================================================================*/

/** @brief Choose the detection by chemistry; restart the SOC for a new pack or after a pause over 30 min. */
static void Voltage_Begin(bool newSoc, uint32_t interval)
{
    lipoBased = BmsOcv_FullMv() <= BMS_OCV_LIPO_FULL_MAX_MV;
    rtVbx_asw_chem_lipo = lipoBased;
    if ((newSoc == true) || (interval > SOC_RESTART_TICKS))
    {
        rtDW_l.is_active_c3_asw_batt_soc_vol_b = 0U; /* its chart starts over from the OCV */
    }
}

/** @brief Restart the model's voltage filter and slope, so that a pause does not look like a slope. */
static void Voltage_Restart(bool newSoc, float meanV)
{
    BmsChart_Gap();
    if (lipoBased == true) /* its chart comes before the SOC model: seed what it reads, too */
    {
        rtDW_l.UD_DSTATE_i = meanV;
        rtDW_l.UD_DSTATE = meanV * 10.0F;
        rtDW_l.Saturation = meanV;
        rtDW_l.Integrator_DSTATE = meanV;
        rtDW_l.Integrator_IC_LOADING = 0U;
        rtDW_l.Integrator_PrevResetState = 0;
        rtDW_l.Diff = 0.0F;
        rtVxx_asw_filtered_voltage = meanV;
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    else
    {
        rtDW_l.Integrator_IC_LOADING = 1U;
    }
    if ((lipoBased == false) || (newSoc == true))
    {
        rtM_j->Timing.TaskCounters.TID[1] = 0U;
    }
}

/** @brief Run the model on the filtered mean cell voltage. */
static void Voltage_StepSoc(float cellV, uint32_t intervalTicks, BmsSocCurrent_Out *out)
{
    rtVxx_bsw_batt_voltage = cellV;
    rtasw_batt_soc_volt_based_est_e = 1.0F;
    rtVxx_bsw_soc_steps = (float)intervalTicks * 0.1F; /* 10 ms ticks to 0.1 s steps */
    asw_batt_soc_vol_based_est_V003_step();

    out->socPercent = rtVnx_asw_soc_percent;
    out->cycleState = rtDW_l.is_c1_asw_batt_soc_vol_based_es;
    out->cycleCount = rtVxx_asw_cycle_count;
    out->capacitySum = rtDW_l.Vxx_asw_capacity_sum;
}

static void Voltage_Seed(uint8_t socPercent)
{
    rtDW_l.soc_out = (float)socPercent;
    rtDW_l.soc_hold_cont = BMS_SOC_HOLD_STEPS;
    rtDW_l.UnitDelay_DSTATE = socPercent;
    rtVnx_asw_soc_percent = socPercent;
}

/**
 * @brief LiHV: the slope the chart wakes on. In Sleep it is the change since Sleep began.
 *
 * Sleep polls every 2 s, too slow for the model's own slope. The anchor follows a slow recovery of the
 * cells (about a minute), so that only a real load or charger, 8 mV or more, wakes the chart. On the
 * first awake reading the step that ended Sleep counts as the start of that load or charge.
 */
static void Voltage_SleepSlope(bool lowPower, bool wakeStep, float meanV, uint32_t intervalTicks)
{
    float moved;

    if (wakeStep == true)
    {
        rtDW_l.slope_slow = sleepAnchorV;
        rtDW_l.UD_DSTATE_i = sleepAnchorV; /* and as the drop of the load */
    }
    if (lowPower == false)
    {
        return;
    }

    moved = meanV - sleepAnchorV;
    rtVxx_asw_filtered_voltage_deri = 0.0F;
    if (fabsf(moved) >= SLEEP_WAKE_V)
    {
        rtVxx_asw_filtered_voltage_deri = moved;
    }
    else
    {
        sleepAnchorV += moved * fminf(1.0F, (float)intervalTicks / SLEEP_DRIFT_TICKS);
    }
}

/*============================================================================*/
/*              CURRENT BUILD: wrapper around soc_current_v001                */
/*============================================================================*/

/**
 * @brief Count the charge of this step and correct it by the OCV at rest.
 * @param gapTicks  The readings paused this long before this one (0: they did not). Nobody saw the current
 *                  meanwhile: the mean of before and after is counted for that time.
 */
static void Current_StepSoc(float cellV, uint32_t intervalTicks, uint32_t gapTicks, BmsSocCurrent_Out *out)
{
    float amps = rtVxx_bsw_batt_current;

    if (gapTicks != 0u)
    {
        rtVxx_bsw_batt_current = 0.5F * (previousAmps + amps);
        intervalTicks = gapTicks;
    }
    /* mOhm to ohm, mAh to Ah */
    BmsSocCurrent_Step(cellV - (amps * (float)cellIrMohm * 0.001F), (float)packCapacityMah * 0.001F, intervalTicks,
                       out);
    rtVxx_bsw_batt_current = amps; /* the state chart uses it next */
    previousAmps = amps;
}

/*============================================================================*/
/*                          SOC AND CYCLES, BOTH BUILDS                       */
/*============================================================================*/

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

    if (BMS_CURRENT_SENSING)
    {
        BmsSocCurrent_Seed(bootSoc);
    }
    else
    {
        Voltage_Seed(bootSoc);
    }
    soc->socPercent = bootSoc;
}

/**
 * @brief Carry the cycle progress over a restart, and publish it for the checkpoint in flash.
 *
 * The voltage chart counts a cycle at a sum of 50 (0.25 per SOC % change), the current model at
 * twice the pack capacity in Ah (all of it out and in again).
 */
static void Models_StepCycleProgress(BmsSocCurrent_Out *soc)
{
    float full = BMS_CURRENT_SENSING ? ((float)packCapacityMah * 0.002F) : CYCLE_SUM_VOLTAGE;
    float progress;

    if (cycleClear == true)
    {
        cycleClear = false;
        cycleCarry = 0u;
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
        cycleCarry = 0u;
    }
    else
    {
        progress = ((soc->capacitySum / full) * (float)BMS_CYCLE_PROGRESS_FULL) + 0.5F;
        cycleProgress = (progress >= (float)(BMS_CYCLE_PROGRESS_FULL - 1u)) ? (uint16_t)(BMS_CYCLE_PROGRESS_FULL - 1u)
                                                                            : (uint16_t)progress;
        return;
    }

    if (soc->cycleState != CYCLE_SUMMING)
    {
        return;
    }
    if (BMS_CURRENT_SENSING)
    {
        BmsSocCurrent_SetCapacitySum(soc->capacitySum);
    }
    else
    {
        rtDW_l.Vxx_asw_capacity_sum = soc->capacitySum;
    }
}

/** @brief Copy this step's outputs into the reading the core is about to publish. */
static void Models_Publish(const BmsSocCurrent_Out *soc, BmsModel_Result *result)
{
    uint32_t completed;

    if (warmup < WARMUP_STEPS)
    {
        warmup++;
    }

    result->sampleValid = true;
    result->ready = (uint8_t)(warmup >= WARMUP_STEPS);
    result->socPercent = soc->socPercent;
    result->batteryState = rtVnx_asw_batt_stt;
    result->capacitySum = soc->capacitySum;
    result->cycleChartState = soc->cycleState;

    readySoc = 0xFFu;
    if (result->ready != 0u)
    {
        readySoc = soc->socPercent;
        bootSoc = 0xFFu;                                    /* used up */
        if (socBaseline && (soc->socPercent > previousSoc)) /* positive SOC changes since boot (frame 0xB3) */
        {
            socGained += soc->socPercent - previousSoc;
        }
        previousSoc = soc->socPercent;
        socBaseline = true;
        result->socGained = socGained;
    }

    completed = (soc->cycleCount >= 1.0F) ? ((uint32_t)soc->cycleCount - 1u) : 0u; /* the models start at 1 */
    totalCycles = (completed > (UINT32_MAX - cycleBase)) ? UINT32_MAX : (cycleBase + completed);
    result->cycleCount = (float)totalCycles;
}

/*============================================================================*/
/*                                 THE STEP                                   */
/*============================================================================*/

void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, int32_t currentMa,
                    bool connected, uint16_t buttonSeconds, BmsModel_Result *result)
{
    BmsSocCurrent_Out soc;
    CellScan scan;
    float filtered;    /* mean cell voltage after the scan filter, V        */
    uint32_t interval; /* ticks since the previous valid reading            */
    uint32_t gap = 0u; /* a pause the coulomb counter bridges               */
    uint8_t wasReady;  /* the results were ready until now                  */
    bool lowPower = periodTicks >= LOW_POWER_TICKS;
    bool newSoc;           /* a new pack or OCV curve: the SOC starts again     */
    bool restart;          /* the filters start again on this reading           */
    bool wakeStep = false; /* first awake reading after Sleep's poll            */
#ifdef BMS_MODELS_DEBUG
    uint8_t previousState;
#endif

    if (result == NULL)
    {
        return;
    }

    /* The counters are valid even when this reading is not. */
    wasReady = result->ready;
    result->socGained = socGained;
    result->cycleCount = (float)totalCycles;
    result->ready = 0u;
    result->sampleValid = false;
#ifdef BMS_MODELS_DEBUG
    result->steps = validSteps;
    result->lastChargeExit = lastChargeExit;
#endif

    if ((cells == NULL) || (cellMap == 0u)) /* no cells configured */
    {
        warmup = 0u;
        return;
    }
    if (Models_ReadCells(cells, cellMap, &scan) == false)
    {
        Models_Invalid(tick, wasReady, result);
        return;
    }

    if (started == false)
    {
        asw_batt_stt_machine_V002_initialize();
        if (!BMS_CURRENT_SENSING)
        {
            asw_batt_soc_vol_based_est_V003_initialize();
        }
        started = true;
    }

    /* What changed since the previous reading? Unsigned subtraction also works when the tick wraps. */
    interval = tick - lastTick;
    newSoc = (lastPeriod == 0u) || (cellMap != lastMap) || (appliedOcvEpoch != ocvEpoch);
    restart =
        (newSoc == true) || (warmup == 0u) || (interval > Models_GapLimit(periodTicks)) || (periodTicks != lastPeriod);
    appliedOcvEpoch = ocvEpoch;

    if (BMS_CURRENT_SENSING)
    {
        if (newSoc == true) /* the model counts from 1 again: carry what it had */
        {
            cycleBase = totalCycles;
            cycleCarry = cycleProgress;
        }
    }
    else
    {
        Voltage_Begin(newSoc, interval);
    }

    if (restart == true)
    {
        Models_RestartFilters(&scan);
        if (BMS_CURRENT_SENSING)
        {
            BmsSocCurrent_Restart(newSoc);
        }
        else
        {
            wakeStep = (lowPower == false) && (lastPeriod >= LOW_POWER_TICKS) && (newSoc == false);
            sleepAnchorV = (wakeStep == true) ? sleepAnchorV : scan.meanV;
            Voltage_Restart(newSoc, scan.meanV);
        }
    }

#ifdef BMS_MODELS_DEBUG
    result->intervalTicks = (lastPeriod == 0u) ? 0u : ((interval > UINT16_MAX) ? UINT16_MAX : (uint16_t)interval);
    previousState = rtVnx_asw_batt_stt;
#endif
    if (restart == true) /* the filters do not run across a gap; the coulomb counter does, up to 2 min */
    {
        gap = ((newSoc == false) && (interval <= CHARGE_GAP_TICKS)) ? interval : 0u;
        interval = periodTicks;
    }
    lastTick = tick;
    lastPeriod = periodTicks;
    lastMap = cellMap;

    if (BMS_CURRENT_SENSING)
    {
        rtVxx_bsw_batt_current = (float)currentMa * 0.001F; /* mA to A */
        filtered = (lowPower == true) ? scan.meanV : Models_CleanScan(&scan);
        Current_StepSoc(filtered, interval, gap, &soc);
    }
    else
    {
        if (lipoBased == true) /* filters its own way, and steps the chart before the SOC model */
        {
            filtered =
                BmsLipo_Step(&scan.meanV, scan.minMv, scan.maxMv, periodTicks, restart, connected, buttonSeconds);
        }
        else if (lowPower == true) /* too slow for the model's 1 s filter: restart it on each reading */
        {
            filtered = scan.meanV;
            rtDW_l.Integrator_IC_LOADING = 1U;
            rtM_j->Timing.TaskCounters.TID[1] = 0U;
        }
        else
        {
            filtered = Models_CleanScan(&scan);
        }
        Voltage_StepSoc(filtered, interval, &soc);
    }

    if (newSoc == true)
    {
        Models_SeedSoc(&soc);
    }
    Models_StepCycleProgress(&soc);

    if (!BMS_CURRENT_SENSING && (lipoBased == true))
    {
        BmsLipo_SocDone(periodTicks);
    }
    else
    {
        if (!BMS_CURRENT_SENSING)
        {
            Voltage_SleepSlope(lowPower, wakeStep, scan.meanV, interval);
        }
        BmsChart_Step(scan.minMv, scan.maxMv, connected, buttonSeconds);
    }

    Models_Publish(&soc, result);

#ifdef BMS_MODELS_DEBUG
#if BMS_CURRENT_SENSING
    result->chartSlope = 0.0F;
    result->chartVoltage100uV = (uint16_t)(filtered * 10000.0F + 0.5F);
    result->estimatorState = rtVnx_soccur_est_state;
#else
    result->chartSlope = rtVxx_asw_filtered_voltage_deri;
    result->chartVoltage100uV = (uint16_t)(rtVxx_asw_filtered_voltage * 10000.0F + 0.5F);
    result->estimatorState = rtVnx_asw_soc_est_state;
#endif
    if ((previousState == CHART_CHARGE) && (rtVnx_asw_batt_stt == CHART_STANDBY))
    {
        lastChargeExit = (result->chartSlope < -0.0001F) ? 2u : 1u; /* fell, or went flat */
    }
    result->meanV = scan.meanV;
    result->socInputV = filtered;
    result->steps = ++validSteps;
    result->lastChargeExit = lastChargeExit;
#else
    (void)filtered;
#endif
}
