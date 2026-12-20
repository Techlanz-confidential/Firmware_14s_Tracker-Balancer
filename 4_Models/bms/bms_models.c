/**
 * @file  bms_models.c
 * @brief BMS wrapper driving the current-sense State Machine (V001) and Adaptive SOC Estimator (V001).
 *
 * Validates cell voltages, suppresses single-scan multiplexer/balancing glitches via
 * a 3-point median and spread-jump filter, passes signed pack current and runtime pack
 * capacity into the Simulink models, seeds the Coulomb/Slope-Matching integrator from
 * OCV on the first valid sample, and maintains cumulative cycle counts and SOC gained.
 */
#include "bms_models.h"
#include "bms_ocv.h"

#include "../generated/soc_current_v001/asw_batt_soc_current_based_est_V001.h"

#include <math.h>
#include <stddef.h>

/*============================================================================*/
/*                            EXTERNAL MODEL LINKAGE                          */
/*============================================================================*/

extern void BmsChart_Step(uint16_t minMv, uint16_t maxMv, float currentA, bool connected, uint16_t buttonSeconds);
extern void asw_batt_stt_machine_current_based_V001_initialize(void);

/* Inputs owned by this wrapper and read by Adaptive_V001 / State_Machine/V001. */
real32_T rtVxx_bsw_batt_capacity_cycleco = 30.0F;
real32_T rtVxx_bsw_batt_capacity_soc_est = 30.0F;
real32_T rtVxx_bsw_batt_current          = 0.0F;
real32_T rtVxx_bsw_batt_voltage          = 0.0F;
real32_T rtasw_batt_soc_current_based_es = 1.0F;

/*============================================================================*/
/*                              MODULE STATE                                  */
/*============================================================================*/

static float f32CapacityAh = 30.0F; /* Nominal pack capacity in Ah (default 30 Ah)  */
static uint32_t lastTick;           /* 10 ms tick of the previous valid reading     */
static uint32_t lastPeriod;         /* Sampling period (ticks) of previous reading  */
static uint16_t lastMap;            /* Cell mask of the previous reading            */
static uint32_t socGained;          /* Positive SOC % points accumulated since boot */
static uint32_t cycleBase   = 1u;   /* Cycle baseline restored from NV storage      */
static volatile uint32_t totalCycles = 1u;

static uint8_t previousSoc;
static bool socBaseline;
static bool socSeeded;              /* One-shot OCV seed applied to Slope Integrator */
static BmsOcv_Curve activeCurve = BMS_OCV_LIPO;
static volatile uint32_t ocvEpoch;  /* Bumped by BLE task when active OCV curve changes */
static uint32_t appliedOcvEpoch;    /* Epoch last synchronized inside BmsModels_Step */
static uint8_t warmup;              /* Valid contiguous samples since last re-seed  */
static float history[2];            /* Two previous valid mean voltages (median)    */
static bool started;                /* Generated Simulink models initialized        */
static uint8_t lastChargeExit;      /* 1 after transitioning Charge (3) -> Standby  */
static uint32_t validSteps;

#define BMS_MODELS_SPREAD_JUMP_MV (150u) /* Single-scan spread spike rejection threshold */
#define BMS_MODELS_SPREAD_STREAK  (8u)   /* Consecutive scans needed to accept wide spread */

static bool bCleanBase;
static uint16_t u16CleanSpreadMv;
static float fCleanMeanV;
static uint16_t u16CleanMinMv;
static uint16_t u16CleanMaxMv;
static uint8_t u8SpreadStreak;

/*============================================================================*/
/*                              LOCAL HELPERS                                 */
/*============================================================================*/

/**
 * @brief Return the middle value of three single-precision voltages to reject 1-scan spikes.
 */
static float BmsModels_Median(float a, float b, float c)
{
    if (a > b)
    {
        float swap = a;
        a          = b;
        b          = swap;
    }
    if (b > c)
    {
        b = c;
    }
    return (a > b) ? a : b;
}

/**
 * @brief Reset transient timing/history state cleanly after an invalid sample or topology change.
 */
static void BmsModels_ResetHistory(uint32_t periodTicks, uint16_t cellMap)
{
    lastPeriod     = periodTicks;
    lastMap        = cellMap;
    warmup         = 0u;
    bCleanBase     = false;
    u8SpreadStreak = 0u;
}

/**
 * @brief Reject single-scan multiplexer/balance torn frames while allowing steady cell spread updates.
 *
 * @param[in,out] pfMean      Raw mean cell voltage on input; clean mean on output.
 * @param[in,out] pu16MinMv   Lowest cell mV on input; clean min on output.
 * @param[in,out] pu16MaxMv   Highest cell mV on input; clean max on output.
 * @param[in]     bReseeded   true on the first reading after boot or period/map change.
 *
 * @return 3-point median filtered cell voltage in volts for SOC input.
 */
static float BmsModels_FilterVoltage(float *pfMean, uint16_t *pu16MinMv, uint16_t *pu16MaxMv, bool bReseeded)
{
    uint16_t u16SpreadMv = (uint16_t)(*pu16MaxMv - *pu16MinMv);
    float fFiltered;

    /* Initialize clean baseline on boot or topology/cadence reset. */
    if ((bReseeded == true) || (bCleanBase == false))
    {
        u16CleanSpreadMv = u16SpreadMv;
        fCleanMeanV      = *pfMean;
        u16CleanMinMv    = *pu16MinMv;
        u16CleanMaxMv    = *pu16MaxMv;
        bCleanBase       = true;
        u8SpreadStreak   = 0u;
    }
    else if ((rtVnx_asw_batt_stt != 11u) && (rtVnx_asw_batt_stt != 12u) &&
             (u16SpreadMv > (uint16_t)(u16CleanSpreadMv + BMS_MODELS_SPREAD_JUMP_MV)) &&
             (u8SpreadStreak < BMS_MODELS_SPREAD_STREAK))
    {
        /* Hold last clean values during brief balancing/MUX torn scans (< 800 ms). */
        u8SpreadStreak++;
        *pfMean    = fCleanMeanV;
        *pu16MinMv = u16CleanMinMv;
        *pu16MaxMv = u16CleanMaxMv;
    }
    else
    {
        /* Genuine change or persistent spread: accept and refresh clean baseline. */
        u8SpreadStreak   = 0u;
        u16CleanSpreadMv = u16SpreadMv;
        fCleanMeanV      = *pfMean;
        u16CleanMinMv    = *pu16MinMv;
        u16CleanMaxMv    = *pu16MaxMv;
    }

    /* Update 2-deep history on warmup/reseed, else compute 3-point median. */
    if (warmup == 0u)
    {
        history[0] = *pfMean;
        history[1] = *pfMean;
        fFiltered  = *pfMean;
    }
    else
    {
        fFiltered  = BmsModels_Median(history[0], history[1], *pfMean);
        history[0] = history[1];
        history[1] = *pfMean;
    }

    return fFiltered;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Restore persisted whole battery cycle count from NVM before the first model step.
 */
void BmsModels_RestoreCycles(uint32_t count)
{
    cycleBase   = (count == 0u) ? 1u : count;
    totalCycles = cycleBase;
}

/**
 * @brief Return the current cumulative cycle count without taking locks.
 */
uint32_t BmsModels_TotalCycles(void)
{
    return totalCycles;
}

/**
 * @brief Set the nominal pack capacity in mAh used by Adaptive V001 Coulomb counting.
 */
void BmsModels_SetCapacity(uint16_t capacityMah)
{
    /* Guard against zero/invalid capacity dividing the Coulomb counter increment by zero. */
    uint16_t u16SafeMah = (capacityMah < 100u) ? 100u : capacityMah;

    f32CapacityAh = (float)u16SafeMah / 1000.0F;
}

/**
 * @brief Select active chemistry OCV curve and schedule OCV re-seed when the active curve changes.
 */
void BmsModels_SetChemistry(const char *pcszChemistry)
{
    BmsOcv_Curve nextCurve = BmsOcv_SetChemistry(pcszChemistry);

    if (nextCurve != activeCurve)
    {
        activeCurve = nextCurve;
        ocvEpoch++;
    }
}

/**
 * @brief Schedule an OCV re-seed if the Custom OCV curve is currently active.
 */
void BmsModels_NotifyOcvUpdated(void)
{
    if (BmsOcv_ActiveCurve() == BMS_OCV_CUSTOM)
    {
        activeCurve = BMS_OCV_CUSTOM;
        ocvEpoch++;
    }
}

/**
 * @brief Execute one step of the current-based State Machine and Adaptive SOC Estimator.
 */
void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, int32_t currentMa,
                    bool connected, uint16_t buttonSeconds, BmsModel_Result *result)
{
    uint16_t minMv = UINT16_MAX;
    uint16_t maxMv = 0u;
    uint32_t sum   = 0u;
    uint8_t count  = 0u;
    uint8_t i;
    uint8_t previousState;
    float mean;
    float filtered;
    float currentA;
    bool bReseeded = false;

    if (result == NULL)
    {
        return;
    }

    /* Initialize Simulink state chart and adaptive SOC model once at boot. */
    if (started == false)
    {
        asw_batt_stt_machine_current_based_V001_initialize();
        asw_batt_soc_current_based_est_V001_initialize();
        started = true;
    }

    if (appliedOcvEpoch != ocvEpoch)
    {
        appliedOcvEpoch                   = ocvEpoch;
        socSeeded                         = false;
        rtDW_l.Integrator_IC_LOADING      = 1U;
        rtM_j->Timing.TaskCounters.TID[1] = 0U;
    }

    result->sampleValid     = false;
    result->ready           = 0u;
    result->lastChargeExit  = lastChargeExit;
    result->steps           = validSteps;
    result->socGained       = socGained;
    result->cycleCount      = (float)totalCycles;
    result->capacitySum     = rtDW_l.Vxx_asw_capacity_sum;
    result->cycleChartState = rtDW_l.is_c1_asw_batt_soc_current_base;

    if ((cells == NULL) || (periodTicks == 0u))
    {
        BmsModels_ResetHistory(0u, cellMap);
        return;
    }

    /* Collect min, max, and mean over all configured pack cells, aborting on open/over-range wires. */
    for (i = 0u; i < 16u; i++)
    {
        if ((cellMap & (1u << i)) == 0u)
        {
            continue;
        }
        if ((cells[i] <= 0) || (cells[i] > 5500))
        {
            BmsModels_ResetHistory(0u, cellMap);
            return;
        }
        if ((uint16_t)cells[i] < minMv)
        {
            minMv = (uint16_t)cells[i];
        }
        if ((uint16_t)cells[i] > maxMv)
        {
            maxMv = (uint16_t)cells[i];
        }
        sum += (uint16_t)cells[i];
        count++;
    }

    if (count == 0u)
    {
        BmsModels_ResetHistory(0u, cellMap);
        return;
    }

    /* Reset warmup counter on topology/cadence switches or missed-deadline measurement gaps. */
    mean = (float)sum / ((float)count * 1000.0F);
    if ((lastPeriod != periodTicks) || (lastMap != cellMap))
    {
        BmsModels_ResetHistory(periodTicks, cellMap);
        bReseeded = true;
    }
    else if ((tick - lastTick) > (periodTicks * 2u))
    {
        warmup         = 0u;
        bCleanBase     = false;
        u8SpreadStreak = 0u;
        bReseeded      = true;
    }

    /* Filter single-scan cell glitches and advance interval accounting. */
    filtered              = BmsModels_FilterVoltage(&mean, &minMv, &maxMv, bReseeded);
    result->intervalTicks = (lastPeriod == 0u) ? 0u
                                               : (((tick - lastTick) > UINT16_MAX) ? UINT16_MAX : (uint16_t)(tick - lastTick));
    lastTick              = tick;

    /* Run current-based State Machine first so rtVnx_asw_batt_stt is fresh for SOC estimation. */
    currentA      = (float)currentMa / 1000.0F;
    previousState = rtVnx_asw_batt_stt;
    BmsChart_Step(minMv, maxMv, currentA, connected, buttonSeconds);

    if ((previousState == 3u) && (rtVnx_asw_batt_stt == 0u))
    {
        lastChargeExit = 1u;
    }
    else if (rtVnx_asw_batt_stt == 3u)
    {
        lastChargeExit = 0u;
    }

    /* Feed capacity, current, filtered cell voltage, and enable flag into Adaptive_V001. */
    rtVxx_bsw_batt_capacity_cycleco = f32CapacityAh;
    rtVxx_bsw_batt_capacity_soc_est = f32CapacityAh;
    rtVxx_bsw_batt_current          = currentA;
    rtVxx_bsw_batt_voltage          = filtered;
    rtasw_batt_soc_current_based_es = 1.0F;

    asw_batt_soc_current_based_est_V001_step();

    /* Seed Slope-Matching Integrator_DSTATE_k from the first computed OCV SOC (starts at 0 otherwise). */
    if (socSeeded == false)
    {
        float fSeed = rtDW_l.ocv_soc;
        if (fSeed < 0.0F)
        {
            fSeed = 0.0F;
        }
        else if (fSeed > 100.0F)
        {
            fSeed = 100.0F;
        }
        rtDW_l.Integrator_DSTATE_k    = fSeed;
        rtDW_l.Integrator             = fSeed;
        rtDW_l.Coulomb_Counter_DSTATE = fSeed;
        rtDW_l.Coulomb_Counter        = fSeed;
        if (fSeed >= 99.99F)
        {
            rtVnx_asw_soc_percent = 100U;
        }
        else if (fSeed >= 99.0F)
        {
            rtVnx_asw_soc_percent = 99U;
        }
        else if (fSeed <= 0.0F)
        {
            rtVnx_asw_soc_percent = 0U;
        }
        else
        {
            rtVnx_asw_soc_percent = (uint8_T)(fSeed + 0.5F);
        }
        rtDW_l.UnitDelay_DSTATE       = rtVnx_asw_soc_percent;
        socSeeded                     = true;
    }

    /* Advance warmup counter up to 20 valid contiguous samples. */
    if (warmup < 20u)
    {
        warmup++;
    }
    validSteps++;

    /* Populate caller's model snapshot. */
    result->meanV             = mean;
    result->socInputV         = filtered;
    result->sampleValid       = true;
    result->lastChargeExit    = lastChargeExit;
    result->steps             = validSteps;
    result->batteryState      = rtVnx_asw_batt_stt;
    result->estimatorState    = rtVnx_asw_soc_est_state;
    result->socPercent        = (rtVnx_asw_soc_percent <= 100u) ? rtVnx_asw_soc_percent : 100u;
    result->chartVoltage100uV = (uint16_t)(rtVxx_asw_filtered_voltage * 10000.0F + 0.5F);
    result->chartSlope        = rtVxx_asw_filtered_voltage_deri;
    result->ready             = (uint8_t)(warmup >= 20u);

    /* Accumulate positive integer SOC steps once warmup finishes. */
    if (socBaseline == false)
    {
        previousSoc = result->socPercent;
        socBaseline = true;
    }
    else if (result->socPercent > previousSoc)
    {
        if (result->ready != 0u)
        {
            socGained += (uint32_t)(result->socPercent - previousSoc);
        }
        previousSoc = result->socPercent;
    }
    else if (result->socPercent < previousSoc)
    {
        previousSoc = result->socPercent;
    }
    result->socGained = socGained;

    /* Export Adaptive_V001 cycle accumulation alongside persisted NV cycle base. */
    {
        uint32_t completed      = (rtVxx_asw_cycle_count >= 1.0F) ? ((uint32_t)rtVxx_asw_cycle_count - 1u) : 0u;
        totalCycles             = (completed > (UINT32_MAX - cycleBase)) ? UINT32_MAX : (cycleBase + completed);
        result->cycleCount      = (float)totalCycles;
        result->capacitySum     = rtDW_l.Vxx_asw_capacity_sum;
        result->cycleChartState = rtDW_l.is_c1_asw_batt_soc_current_base;
    }
}
