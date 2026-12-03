#include "bms_models.h"
#include "../generated/soc_v003/asw_batt_soc_vol_based_est_V003.h"
#include <stddef.h>

extern void BmsChart_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds);
extern void asw_batt_stt_machine_V002_initialize(void);
extern uint8_T rtVnx_asw_batt_stt;
real32_T rtVxx_bsw_batt_voltage;
real32_T rtasw_batt_soc_volt_based_est_e;

static uint32_t lastTick;
static uint32_t lastPeriod;
static uint16_t lastMap;
static uint8_t warmup;
static float history[2];
static bool started;

static float median(float a, float b, float c)
{
    if ((a >= b) == (a <= c))
    {
        return a;
    }

    if ((b >= a) == (b <= c))
    {
        return b;
    }

    return c;
}

void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, bool connected,
                    uint16_t buttonSeconds, BmsModel_Result *result)
{
    uint16_t minMv = UINT16_MAX, maxMv = 0;
    uint32_t sum = 0;
    uint8_t count = 0, i;
    float mean, filtered;

    if (result == NULL)
    {
        return;
    }

    result->ready = 0;

    if (cells == NULL || cellMap == 0)
    {
        warmup = 0;

        return;
    }

    for (i = 0; i < 16; i++)
    {
        if ((cellMap & (1u << i)) == 0u)
        {
            continue;
        }

        if (cells[i] <= 0 || cells[i] > 5500)
        {
            warmup = 0;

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

    if (!started)
    {
        asw_batt_soc_vol_based_est_V003_initialize();
        asw_batt_stt_machine_V002_initialize();
        started = true;
    }

    mean = (float)sum / ((float)count * 1000.0F);
    /* Wrapper only (generated code unmodified): a "gap" is judged against the
     * current reading period (100 ms awake, 5 s in low power). A change of
     * period also re-seeds once, so the first slow sample cannot look like a
     * step and wake the chart from Sleep by itself. */
    if (warmup == 0 || (tick - lastTick) > (2u * periodTicks) || periodTicks != lastPeriod || cellMap != lastMap)
    {
        /* Seed both differentiators at the real operating point after a gap. */
        rtDW_l.UD_DSTATE_i = mean;
        rtDW_l.UD_DSTATE = mean * 10.0F;
        rtDW_l.Saturation = mean;
        rtDW_l.Integrator_DSTATE = mean;
        rtDW_l.Integrator_IC_LOADING = 0;
        rtDW_l.Integrator_PrevResetState = 0;
        rtDW_l.Diff = 0.0F;
        rtVxx_asw_filtered_voltage = mean;
        rtVxx_asw_filtered_voltage_deri = 0.0F;
        history[0] = history[1] = mean;
        warmup = 0;
    }

    lastTick = tick;
    lastPeriod = periodTicks;
    lastMap = cellMap;
    filtered = median(history[0], history[1], mean);
    history[0] = history[1];
    history[1] = mean;
    BmsChart_Step(minMv, maxMv, connected, buttonSeconds);
    rtVxx_bsw_batt_voltage = filtered;
    rtasw_batt_soc_volt_based_est_e = 1.0F;
    asw_batt_soc_vol_based_est_V003_step();

    if (warmup < 20u)
    {
        warmup++;
    }

    result->ready = (uint8_t)(warmup >= 20u);
    result->socPercent = rtVnx_asw_soc_percent;
    result->estimatorState = rtVnx_asw_soc_est_state;
    result->batteryState = rtVnx_asw_batt_stt;
}
