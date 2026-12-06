/**
 * @file  bms_models.c
 * @brief Wrapper that feeds the generated MATLAB models each AFE reading:
 *        the voltage-based SOC estimator (soc_v003) and the battery state
 *        chart (stt_v002, via bms_chart.c). Generated code is not modified;
 *        all adaptation (filtering, gap handling, seeding) happens here.
 *
 * Context: the BMS software interrupt (bms_core.c), on completion of each
 * cell burst. Target spacing is 100 ms awake and 5 s in low power.
 */
#include "bms_models.h"
#include "../generated/soc_v003/asw_batt_soc_vol_based_est_V003.h" /* SOC model API and its state */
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

void BmsModels_RestoreCycles(uint32_t count)
{
    cycleBase = count;
    totalCycles = count;
}

uint32_t BmsModels_TotalCycles(void)
{
    return totalCycles;
}
static uint8_t previousSoc;
static bool socBaseline;
static uint8_t warmup;      /* readings since the last re-seed, saturates at 20   */
static float history[2];    /* the two previous mean voltages (median filter)    */
static bool started;        /* generated models initialised                       */
static uint8_t lastChargeExit;
static uint32_t validSteps;

/* Median of three: removes a single-sample spike from the mean cell voltage. */
static float median(float a, float b, float c)
{
    if (a > b)
    {
        float swap = a;
        a = b;
        b = swap;
    }

    return c < a ? a : (c > b ? b : c);
}

/*
 * One model step for one AFE reading.
 * cells: VC1..VC16 in mV (raw AFE channels), cellMap: used channels,
 * tick: 10 ms tick of this reading, periodTicks: expected ticks between
 * readings, connected/buttonSeconds: chart inputs, result: model outputs.
 */
void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, bool connected,
                    uint16_t buttonSeconds, BmsModel_Result *result)
{
    uint16_t minMv = UINT16_MAX, maxMv = 0; /* lowest / highest used cell, mV         */
    uint32_t sum = 0;                       /* sum of used cells, mV (14 x 5500 fits) */
    uint8_t count = 0, i;                   /* used cells, channel index              */
    float mean, filtered;                   /* mean cell voltage, after the median    */
    uint8_t previousState;

    if (result == NULL) /* nowhere to report: nothing to do */
    {
        return;
    }

    result->socGained = socGained;
    result->cycleCount = (float)totalCycles;
    result->ready = 0; /* not ready until this reading proves valid */
    result->sampleValid = false;
    result->steps = validSteps;
    result->lastChargeExit = lastChargeExit;

    if (cells == NULL || cellMap == 0) /* no data or no cells configured */
    {
        warmup = 0; /* start the 20-sample warm-up again later */

        return;
    }

    for (i = 0; i < 16; i++) /* the 16 AFE channels */
    {
        if ((cellMap & (1u << i)) == 0u) /* channel not used on this pack */
        {
            continue;
        }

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

    if (!started) /* first valid reading: initialise both generated models once */
    {
        asw_batt_soc_vol_based_est_V003_initialize();
        asw_batt_stt_machine_V002_initialize();
        started = true;
    }

    mean = (float)sum / ((float)count * 1000.0F); /* mean cell voltage, volts */
    /* Wrapper only (generated code unmodified): a "gap" is judged against the
     * current reading period (100 ms awake, 5 s in low power). A change of
     * period also re-seeds once, so the first slow sample cannot look like a
     * step and wake the chart from Sleep by itself. */
    if (warmup == 0 || (tick - lastTick) > (2u * periodTicks) || periodTicks != lastPeriod || cellMap != lastMap)
    {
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
        socBaseline = false;
        history[0] = history[1] = mean;         /* median filter history                  */
        warmup = 0;                             /* 20 readings before results count       */
    }

    uint32_t interval = lastPeriod == 0u ? 0u : tick - lastTick;
    result->intervalTicks = interval > UINT16_MAX ? UINT16_MAX : (uint16_t)interval;
    lastTick = tick;
    
    lastPeriod = periodTicks;
    lastMap = cellMap;
    filtered = median(history[0], history[1], mean); /* spike-free mean                     */
    
    history[0] = history[1];                         /* shift the median window             */
    history[1] = mean;
    
    result->meanV = mean;
    result->socInputV = filtered;
    result->chartSlope = rtVxx_asw_filtered_voltage_deri;
    result->chartVoltage100uV = (uint16_t)(rtVxx_asw_filtered_voltage * 10000.0F + 0.5F);
    previousState = rtVnx_asw_batt_stt;
    BmsChart_Step(minMv, maxMv, connected, buttonSeconds);
    if (previousState == 3u && rtVnx_asw_batt_stt == 0u)
    {
        /* V002 can leave Charge on a falling slope or a sustained flat voltage. */
        lastChargeExit = result->chartSlope < -0.0005F ? 2u : 1u;
    }
    rtVxx_bsw_batt_voltage = filtered;                     /* SOC model input                  */
    
    rtasw_batt_soc_volt_based_est_e = 1.0F;                /* estimator enabled                */
    asw_batt_soc_vol_based_est_V003_step();                /* generated SOC step               */

    if (warmup < 20u) /* count up to 20 valid readings after a re-seed */
    {
        warmup++;
    }

    result->sampleValid = true;
    result->steps = ++validSteps;
    result->lastChargeExit = lastChargeExit;
    result->ready = (uint8_t)(warmup >= 20u);         /* SOC trusted after 20 readings  */
    result->socPercent = rtVnx_asw_soc_percent;       /* generated SOC output, 0..100   */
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
    result->estimatorState = rtVnx_asw_soc_est_state; /* generated estimator state      */
    result->batteryState = rtVnx_asw_batt_stt;        /* generated chart state (0..12)  */
    uint32_t completed = rtVxx_asw_cycle_count >= 1.0F ? (uint32_t)rtVxx_asw_cycle_count - 1u : 0u;
    totalCycles = completed > UINT32_MAX - cycleBase ? UINT32_MAX : cycleBase + completed;
    result->cycleCount = (float)totalCycles;
    result->capacitySum = rtDW_l.Vxx_asw_capacity_sum; /* progress toward the next one  */
    result->cycleChartState = rtDW_l.is_c1_asw_batt_soc_vol_based_es;
}
