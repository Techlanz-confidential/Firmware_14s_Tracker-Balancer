/**
 * @file  bms_soc_current.c
 * @brief Links the generated coulomb-counting SOC model (soc_current_v001) next to
 *        the voltage-based one (soc_v003), which exports the same symbol names.
 *
 * Only renames and glue. Tuning lives in the generated file (its HAND EDITS block).
 *
 *   BmsSocCurrent_Step(cell voltage without I x R, capacity, step length)
 *        |
 *   coulomb counter: SOC += A x h / Ah x 100      example: 30 A for 0.1 s of 30 Ah = +0.00278 %
 *        |
 *   at most 0.5 A for 30 min (rest)? -- yes --> the counter moves to the SOC of the OCV curve
 *        |
 *   full (Charge, top of the curve, current tapered) -> 100 %;  empty (Discharge, bottom) -> 0 %
 *        |
 *   displayed SOC with hysteresis, cycle count: 2 x capacity in Ah moved = one cycle
 */
#define rtDW_l                          rtDW_soccur
#define rtM_j                           rtM_soccur
#define DW_l5                           DW_soccur_t
#define RT_MODEL_d                      RT_MODEL_soccur_t
#define tag_RTM_j                       tag_RTM_soccur
#define rtVnx_asw_soc_est_state         rtVnx_soccur_est_state
#define rtVnx_asw_soc_percent           rtVnx_soccur_percent
#define rtVxx_asw_cycle_count           rtVxx_soccur_cycle_count
#define rtVxx_asw_filtered_voltage      rtVxx_soccur_filtered_voltage
#define rtVxx_asw_filtered_voltage_deri rtVxx_soccur_filtered_voltage_deri
#define rtVxx_bsw_batt_voltage          rtVxx_soccur_voltage
#include "../generated/soc_current_v001/asw_batt_soc_current_based_est_V001.c"
#include "bms_soc_current.h"

real32_T rtVxx_bsw_batt_voltage;          /* mean cell voltage less the I x R drop, V */
real32_T rtVxx_bsw_batt_capacity_cycleco; /* Ah                                       */
real32_T rtVxx_bsw_batt_capacity_soc_est; /* Ah                                       */
real32_T rtVxx_bsw_step_scale;            /* step length, 1.0 = 0.1 s                 */
real32_T rtasw_batt_soc_current_based_es; /* always enabled                           */

void BmsSocCurrent_Restart(bool newSoc)
{
    if (newSoc == true) /* start again from the OCV */
    {
        rtDW_l = (DW_l5){0};
        asw_batt_soc_current_based_est_V001_initialize();
    }

    rtDW_l.Integrator_IC_LOADING      = 1U; /* voltage filter and slope start here  */
    rtM_j->Timing.TaskCounters.TID[1] = 0U;
}

void BmsSocCurrent_Step(float cellV, float capacityAh, uint32_t stepTicks, BmsSocCurrent_Out *out)
{
    rtVxx_bsw_batt_voltage          = cellV;
    rtVxx_bsw_batt_capacity_cycleco = capacityAh;
    rtVxx_bsw_batt_capacity_soc_est = capacityAh;
    rtVxx_bsw_step_scale            = (float)stepTicks * 0.1F; /* 10 ms ticks to 0.1 s steps */
    rtasw_batt_soc_current_based_es = 1.0F;
    asw_batt_soc_current_based_est_V001_step();

    out->socPercent     = rtVnx_asw_soc_percent;
    out->cycleState     = rtDW_l.is_c1_asw_batt_soc_current_base;
    out->cycleCount     = rtVxx_asw_cycle_count;
    out->capacitySum    = rtDW_l.Vxx_asw_capacity_sum;
}

void BmsSocCurrent_Seed(uint8_t socPercent)
{
    rtDW_l.Coulomb_Counter        = (real32_T)socPercent;
    rtDW_l.Coulomb_Counter_DSTATE = (real32_T)socPercent;
    rtDW_l.Integrator             = (real32_T)socPercent;
    rtDW_l.Integrator_DSTATE_k    = (real32_T)socPercent;
    rtVnx_asw_soc_percent         = socPercent;
    rtDW_l.UnitDelay_DSTATE       = socPercent;

    /* Not rested yet, as far as known: the OCV correction needs its 30 min first. */
    rtDW_l.is_c3_asw_batt_soc_current_base = IN_ACTIVE_STATE;
    rtDW_l.count                           = 0.0F;
    rtVnx_asw_soc_est_state                = 3U;
}

void BmsSocCurrent_SetCapacitySum(float ah)
{
    rtDW_l.Vxx_asw_capacity_sum = ah;
}
