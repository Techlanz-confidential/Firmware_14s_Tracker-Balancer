/*
 * File: asw_batt_soc_vol_based_est_V003.c
 *
 * Code generated for Simulink model 'asw_batt_soc_vol_based_est_V003'.
 *
 * Model version                  : 9.185
 * Simulink Coder version         : 24.1 (R2024a) 19-Nov-2023
 * C/C++ source code generated on : Sat May  9 19:31:33 2026
 *
 * Target selection: ert.tlc
 * Embedded hardware selection: ARM Compatible->ARM Cortex-M
 * Code generation objectives:
 *    1. Execution efficiency
 *    2. RAM efficiency
 * Validation result: Not run
 */

#include "asw_batt_soc_vol_based_est_V003.h"
#include "rtwtypes.h"
#include <math.h>

/* Named constants for Chart: '<S1>/cycle_count' */
#define IN_CAPACITY_SUMMATION          ((uint8_T)1U)
#define IN_INITIALIZATION_AND_RESET    ((uint8_T)2U)

/* Named constants for Chart: '<S1>/ocv_based_soc' */
#define IN_ACTIVE_STATE                ((uint8_T)1U)
#define IN_INITIALIZATION              ((uint8_T)2U)
#define IN_REST_STATE                  ((uint8_T)3U)

/*
 * HAND EDITS TO THE GENERATED CODE. Mirror these in Simulink before regenerating.
 *
 * With rtVbx_asw_chem_lipo (4.2 V cells) 1 does not apply: the 1 s difference, as generated and
 * released on VWL_VTG_Prod. 2 and 3 are for every chemistry.
 *
 * 1. Slope ('<S5>'): the 1 s sample difference is replaced by the difference of a
 *    5 s and a 25 s average. LiHV charges at about 0.3 mV/s per cell and discharges
 *    at 0.3..1.2 mV/s, below the noise of a 1 s difference. A load or charger step
 *    still shows at once (a 20 mV step reads 0.2 mV/s after 1 s, 0.7 mV/s after 5 s).
 * 2. SOC output: rate limited by battery state to what the pack can physically do (per 0.1 s;
 *    rtVxx_bsw_soc_steps is the length of this step, so that Sleep's poll counts right),
 *    so the IR drop or rebound of a load or charger cannot make it jump.
 * 4. In Discharge the voltage drop of the load is added back before the OCV curve is read.
 *    The drop is measured, not configured: whatever the voltage moves faster than a cell
 *    can discharge is the load changing, down or up. It fades out towards the bottom
 *    of the curve, where the display must be on the low side.
 * 3. The displayed percent has hysteresis: noise at a rounding boundary used to
 *    toggle it, and every toggle was counted as cycle capacity.
 */
#define SLOPE_FAST_GAIN      (0.2F)    /* 1/5 s                                          */
#define SLOPE_SLOW_GAIN      (0.04F)   /* 1/25 s                                         */
#define SLOPE_PER_DIFF       (0.05F)   /* 1/(25 s - 5 s): average difference to V/s      */
#define SOC_CHG_STEP         (0.006F)  /* Charge: % per 0.1 s = 0.06 %/s, about 2C       */
#define SOC_DSG_STEP         (0.02F)   /* Discharge: 0.2 %/s, about 7C                   */
#define SOC_EMPTY_STEP       (0.1F)    /* Discharge at 0 % voltage: 1 %/s                */
#define SOC_RELAX_STEP       (0.00167F)/* Standby and Sleep: 1 % a minute towards the OCV */
#define SOC_HOLD_STEPS       BMS_SOC_HOLD_STEPS /* grace time after a load or charger goes away */
#define SAG_STEP_V           (0.003F)  /* V in 1 s: faster than 6C of discharge = the load       */
#define SAG_OCV_V            (0.001F)  /* V in 1 s: what the discharge itself may add            */
#define SAG_MAX_V            (0.150F)  /* V: at most this is added back                          */
#define SAG_FULL_V           (3.45F)   /* V, loaded: all of it from here up ...                  */
#define SAG_NONE_V           (3.30F)   /* ... none of it from here down                          */
#define SAG_FORGET           (0.983F)  /* a second outside Discharge: gone in minutes            */
#define SOC_DISPLAY_HYST     (0.55F)   /* % change needed before the display moves       */

/* Exported data definition */

/* Data with Exported storage */
uint8_T rtVnx_asw_soc_est_state;       /* '<Root>/Vnx_asw_soc_est_state' */
uint8_T rtVnx_asw_soc_percent;         /* '<Root>/Vnx_asw_soc_percent' */
real32_T rtVxx_asw_load_sag;           /* HAND EDIT: voltage drop of the present load, V */
real32_T rtVxx_asw_cycle_count;        /* '<Root>/Vxx_asw_cycle_count' */
real32_T rtVxx_asw_filtered_voltage;   /* '<Root>/Vxx_asw_filtered_voltage' */
real32_T rtVxx_asw_filtered_voltage_deri;
                              /* '<Root>/Vxx_asw_filtered_voltage_derivative' */

/* Block signals and states (default storage) */
DW_l5 rtDW_l;

/* Real-time model */
static RT_MODEL_d rtM_j_;
RT_MODEL_d *const rtM_j = &rtM_j_;
#include "../../bms/bms_ocv.h"
static void socfromocv(real32_T rtasw_batt_soc_vol_base_u_Vcell, real32_T
  *rtasw_batt_soc_vol_based__y_soc);
static void rate_scheduler(void);
/*
 *         This function updates active task flag for each subrate.
 *         The function is called at model base rate, hence the
 *         generated code self-manages all its subrates.
 */
static void rate_scheduler(void)
{
  /* Compute which subrates run during the next base time step.  Subrates
   * are an integer multiple of the base rate counter.  Therefore, the subtask
   * counter is reset when it reaches its limit (zero means run).
   */
  (rtM_j->Timing.TaskCounters.TID[1])++;
  if ((rtM_j->Timing.TaskCounters.TID[1]) > 9) {/* Sample time: [1.0s, 0.0s] */
    rtM_j->Timing.TaskCounters.TID[1] = 0;
  }
}

/* Output and update for function-call system: '<S6>/socfromocv' */
static void socfromocv(real32_T rtasw_batt_soc_vol_base_u_Vcell, real32_T
  *rtasw_batt_soc_vol_based__y_soc)
{
  /* Lookup_n-D: '<S15>/ocv_soc' */
  *rtasw_batt_soc_vol_based__y_soc = BmsOcv_Percent(rtasw_batt_soc_vol_base_u_Vcell);
}

/* HAND EDIT 4: the cell voltage without the drop of the load. */
static real32_T volt_unloaded(real32_T volt)
{
  real32_T part = (volt - SAG_NONE_V) / (SAG_FULL_V - SAG_NONE_V);
  if (rtVnx_asw_batt_stt != 2U) {
    return volt;
  }

  return volt + rtVxx_asw_load_sag * fmaxf(0.0F, fminf(part, 1.0F));
}

/* Model step function */
void asw_batt_soc_vol_based_est_V003_step(void)
{
  real32_T rtb_Integrator;
  real32_T rtb_abs_voltage;
  real32_T rtb_soc_fall;
  real32_T rtb_soc_rise;
  boolean_T guard1;
  boolean_T rtb_LogicalOperator;
  boolean_T rtb_RelationalOperator;

  /* Outputs for Enabled SubSystem: '<Root>/asw_batt_soc_volt_based_est_100ms' incorporates:
   *  EnablePort: '<S1>/asw_batt_soc_volt_based_est_enable'
   */
  /* Inport: '<Root>/asw_batt_soc_volt_based_est_enable' */
  if (rtasw_batt_soc_volt_based_est_e > 0.0F) {
    if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
      /* Fcn: '<S8>/Avoid Divide by Zero' incorporates:
       *  Constant: '<S8>/Time constant'
       *  MinMax: '<S8>/Max'
       */
      rtDW_l.AvoidDividebyZero = fmaxf(rtDW_l.Probe[0], 1.02F);

      /* Logic: '<S8>/Logical Operator' incorporates:
       *  Constant: '<S12>/Constant'
       *  Constant: '<S8>/Time constant'
       *  RelationalOperator: '<S12>/Compare'
       *  Sum: '<S8>/Sum1'
       */
      rtb_LogicalOperator = ((1.02F - rtDW_l.Probe[0]) <= 0.0F);

      /* DiscreteIntegrator: '<S14>/Integrator' incorporates:
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       */
      if (rtDW_l.Integrator_IC_LOADING != 0) {
        rtDW_l.Integrator_DSTATE = rtVxx_bsw_batt_voltage;
        rtDW_l.slope_fast = rtVxx_bsw_batt_voltage;
        rtDW_l.slope_slow = rtVxx_bsw_batt_voltage;
        rtDW_l.UD_DSTATE_i = rtVxx_bsw_batt_voltage;
        rtDW_l.UD_DSTATE = rtVxx_bsw_batt_voltage * 10.0F;
      }

      if (rtb_LogicalOperator || (rtDW_l.Integrator_PrevResetState != 0)) {
        rtDW_l.Integrator_DSTATE = rtVxx_bsw_batt_voltage;
      }

      /* Saturate: '<S14>/Saturation' incorporates:
       *  DiscreteIntegrator: '<S14>/Integrator'
       */
      rtDW_l.Saturation = rtDW_l.Integrator_DSTATE;

      /* Lookup_n-D: '<S1>/ocv_soc' incorporates:
       *  Saturate: '<S14>/Saturation'
       */
      rtDW_l.ocv_soc = BmsOcv_Percent(volt_unloaded(rtDW_l.Saturation));
    }

    /* SampleTimeMath: '<S7>/TSamp' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_voltage'
     *
     * About '<S7>/TSamp':
     *  y = u * K where K = 1 / ( w * Ts )
     *   */
    rtb_Integrator = rtVxx_bsw_batt_voltage * 10.0F;

    /* Abs: '<S1>/abs_voltage' incorporates:
     *  Sum: '<S7>/Diff'
     *  UnitDelay: '<S7>/UD'
     *
     * Block description for '<S7>/Diff':
     *
     *  Add in CPU
     *
     * Block description for '<S7>/UD':
     *
     *  Store in Global RAM
     */
    rtb_abs_voltage = fabsf(rtb_Integrator - rtDW_l.UD_DSTATE);

    /* Chart: '<S1>/ocv_based_soc' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_voltage'
     */
    if (rtDW_l.is_active_c3_asw_batt_soc_vol_b == 0U) {
      rtDW_l.is_active_c3_asw_batt_soc_vol_b = 1U;
      rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_INITIALIZATION;

      /* Outport: '<Root>/Vnx_asw_soc_est_state' */
      rtVnx_asw_soc_est_state = 1U;
      rtDW_l.del_v_thr = 0.0012F;

      /* Outputs for Function Call SubSystem: '<S6>/socfromocv' */
      socfromocv(rtVxx_bsw_batt_voltage, &rtDW_l.soc);
      rtDW_l.soc_out = rtDW_l.soc;     /* first step or re-initialise: no ramp */
      rtDW_l.soc_hold_cont = 0U;
      rtVnx_asw_soc_percent = MAX_uint8_T;

      /* End of Outputs for SubSystem: '<S6>/socfromocv' */
    } else {
      guard1 = false;
      switch (rtDW_l.is_c3_asw_batt_soc_vol_based_es) {
       case IN_ACTIVE_STATE:
        /* Outport: '<Root>/Vnx_asw_soc_est_state' */
        rtVnx_asw_soc_est_state = 3U;
        if ((rtb_abs_voltage < rtDW_l.del_v_thr) && (rtDW_l.count < 1800.0F)) {
          rtDW_l.soc = rtDW_l.ocv_soc;
          guard1 = true;
        } else if ((rtb_abs_voltage <= rtDW_l.del_v_thr) && (rtDW_l.count >=
                    1800.0F)) {
          rtDW_l.count = 0.0F;
          rtDW_l.soc = rtDW_l.ocv_soc;
          rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_REST_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 2U;
        } else if (rtb_abs_voltage < rtDW_l.del_v_thr) {
          rtDW_l.count = 0.0F;
          rtDW_l.soc = rtDW_l.ocv_soc;
          guard1 = true;
        } else {
          rtDW_l.soc = rtDW_l.ocv_soc;
        }
        break;

       case IN_INITIALIZATION:
        /* Outport: '<Root>/Vnx_asw_soc_est_state' */
        rtVnx_asw_soc_est_state = 1U;
        if (rtb_abs_voltage <= rtDW_l.del_v_thr) {
          rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_REST_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 2U;
        } else if (rtb_abs_voltage >= rtDW_l.del_v_thr) {
          rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_ACTIVE_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 3U;
          rtDW_l.count = 0.1F;
        }
        break;

       default:
        /* Outport: '<Root>/Vnx_asw_soc_est_state' */
        /* case IN_REST_STATE: */
        rtVnx_asw_soc_est_state = 2U;
        if (rtb_abs_voltage >= rtDW_l.del_v_thr) {
          rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_ACTIVE_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 3U;
          rtDW_l.count = 0.1F;
        } else {
          /* Outputs for Function Call SubSystem: '<S6>/socfromocv' */
          socfromocv(volt_unloaded(rtVxx_bsw_batt_voltage), &rtDW_l.soc);

          /* End of Outputs for SubSystem: '<S6>/socfromocv' */
        }
        break;
      }

      if (guard1) 
      {
        rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_ACTIVE_STATE;
        rtDW_l.count += 0.1F;
      }
    }

    /* End of Chart: '<S1>/ocv_based_soc' */

    /* Saturate: '<S1>/SOC_saturation' */
    if (rtDW_l.soc > 100.0F) 
    {
      rtb_abs_voltage = 100.0F;
    } else if (rtDW_l.soc < 0.0F) 
    {
      rtb_abs_voltage = 0.0F;
    } else 
    {
      rtb_abs_voltage = rtDW_l.soc;
    }

    /* HAND EDIT 2: rate limit by battery state (3 Charge, 2 Discharge, 11/12 Sleep). */
    if ((rtVnx_asw_batt_stt == 2U) || (rtVnx_asw_batt_stt == 3U)) {
      rtDW_l.soc_hold_cont = 0U;
    } else if ((rtDW_l.batt_stt_last == 2U) || (rtDW_l.batt_stt_last == 3U)) {
      rtDW_l.soc_hold_cont = SOC_HOLD_STEPS;
    }

    rtDW_l.batt_stt_last = rtVnx_asw_batt_stt;
    rtb_soc_rise = SOC_RELAX_STEP;
    rtb_soc_fall = SOC_RELAX_STEP;
    if (rtVnx_asw_batt_stt == 3U) {
      rtb_soc_rise = SOC_CHG_STEP;
      rtb_soc_fall = 0.0F;
    } else if (rtVnx_asw_batt_stt == 2U) {
      rtb_soc_rise = 0.0F;
      rtb_soc_fall = (rtb_abs_voltage <= 0.0F) ? SOC_EMPTY_STEP : SOC_DSG_STEP;
    } else if (rtDW_l.soc_hold_cont > 0U) {
      rtDW_l.soc_hold_cont = (uint16_T)fmaxf((real32_T)rtDW_l.soc_hold_cont -
        rtVxx_bsw_soc_steps, 0.0F);
      rtb_soc_rise = 0.0F;
      rtb_soc_fall = 0.0F;
    }

    rtb_soc_rise *= rtVxx_bsw_soc_steps;
    rtb_soc_fall *= rtVxx_bsw_soc_steps;
    rtb_abs_voltage -= rtDW_l.soc_out;
    if (rtb_abs_voltage > rtb_soc_rise) {
      rtb_abs_voltage = rtb_soc_rise;
    } else if (rtb_abs_voltage < -rtb_soc_fall) {
      rtb_abs_voltage = -rtb_soc_fall;
    }

    rtDW_l.soc_out += rtb_abs_voltage;
    if ((rtDW_l.soc >= 99.99F) && (rtDW_l.soc_out >= 99.0F)) {
      rtDW_l.soc_out = 100.0F;         /* full */
    }

    /* Outport: '<Root>/Vnx_asw_soc_percent'. HAND EDIT 3: hysteresis; 99 % is held
     * until genuinely full. */
    if (rtDW_l.soc_out >= 99.99F) {
      rtVnx_asw_soc_percent = 100U;
    } else if (rtDW_l.soc_out <= 0.0F) {
      rtVnx_asw_soc_percent = 0U;
    } else if (fabsf(rtDW_l.soc_out - (real32_T)rtVnx_asw_soc_percent) >
               SOC_DISPLAY_HYST) {
      rtVnx_asw_soc_percent = (rtDW_l.soc_out >= 99.0F) ? 99U : (uint8_T)
        (rtDW_l.soc_out + 0.5F);
    }

    /* RelationalOperator: '<S3>/Relational Operator' incorporates:
     *  Outport: '<Root>/Vnx_asw_soc_percent'
     *  UnitDelay: '<S3>/Unit Delay'
     */
    rtb_RelationalOperator = (rtVnx_asw_soc_percent != rtDW_l.UnitDelay_DSTATE);

    /* Chart: '<S1>/cycle_count' */
    if (rtDW_l.is_active_c1_asw_batt_soc_vol_b == 0U) {
      rtDW_l.is_active_c1_asw_batt_soc_vol_b = 1U;
      rtDW_l.is_c1_asw_batt_soc_vol_based_es = IN_INITIALIZATION_AND_RESET;

      /* Outport: '<Root>/Vxx_asw_cycle_count' */
      rtVxx_asw_cycle_count = 1.0F;
    } else if (rtDW_l.is_c1_asw_batt_soc_vol_based_es == IN_CAPACITY_SUMMATION)
    {
      if (rtb_RelationalOperator) {
        rtDW_l.Ah = 25.0F;
        rtDW_l.Vxx_asw_capacity_sum += 0.25F;
      } else if (rtDW_l.Vxx_asw_capacity_sum >= 2.0F * rtDW_l.Ah) {
        rtDW_l.is_c1_asw_batt_soc_vol_based_es = IN_INITIALIZATION_AND_RESET;

        /* Outport: '<Root>/Vxx_asw_cycle_count' */
        rtVxx_asw_cycle_count = rtVxx_asw_cycle_count + 1.0F;
      }

      /* case IN_INITIALIZATION_AND_RESET: */
    } else if (rtb_RelationalOperator) {
      rtDW_l.is_c1_asw_batt_soc_vol_based_es = IN_CAPACITY_SUMMATION;
      rtDW_l.Ah = 25.0F;
      rtDW_l.Vxx_asw_capacity_sum = 0.25F;
    }

    /* End of Chart: '<S1>/cycle_count' */
    if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
      /* Sum: '<S5>/Diff' incorporates:
       *  SampleTimeMath: '<S5>/TSamp'
       *  UnitDelay: '<S5>/UD'
       *
       * About '<S5>/TSamp':
       *  y = u * K where K = 1 / ( w * Ts )
       *  Multiplication by K = weightedTsampQuantized is being
       *  done implicitly by changing the scaling of the input signal.
       *  No work needs to be done here.  Downstream blocks may need
       *  to do work to handle the scaling of the output; this happens
       *  automatically.
       *   *
       * Block description for '<S5>/Diff':
       *
       *  Add in CPU
       *
       * Block description for '<S5>/UD':
       *
       *  Store in Global RAM
       */
      /* HAND EDIT 1: slope from a 5 s and a 25 s average. */
      rtDW_l.slope_fast += SLOPE_FAST_GAIN * (rtDW_l.Saturation -
        rtDW_l.slope_fast);
      rtDW_l.slope_slow += SLOPE_SLOW_GAIN * (rtDW_l.Saturation -
        rtDW_l.slope_slow);
      rtDW_l.Diff = (rtDW_l.slope_fast - rtDW_l.slope_slow) * SLOPE_PER_DIFF;
      if (rtVbx_asw_chem_lipo) {
        rtDW_l.Diff = rtDW_l.Saturation - rtDW_l.UD_DSTATE_i;
      }

      /* HAND EDIT 4: the drop of the load. */
      rtb_soc_fall = rtDW_l.UD_DSTATE_i - rtDW_l.Saturation;
      if (fabsf(rtb_soc_fall) > SAG_STEP_V) {
        rtVxx_asw_load_sag += rtb_soc_fall - SAG_OCV_V;
      }

      if (rtVnx_asw_batt_stt != 2U) {
        rtVxx_asw_load_sag *= SAG_FORGET;
      }

      rtVxx_asw_load_sag = fmaxf(0.0F, fminf(rtVxx_asw_load_sag, SAG_MAX_V));

      rtDW_l.UD_DSTATE_i = rtDW_l.Saturation;

      /* Update for DiscreteIntegrator: '<S14>/Integrator' incorporates:
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       *  Product: '<S2>/1//T'
       *  Sum: '<S2>/Sum1'
       */
      rtDW_l.Integrator_IC_LOADING = 0U;
      rtDW_l.Integrator_DSTATE += 1.0F / rtDW_l.AvoidDividebyZero *
        (rtVxx_bsw_batt_voltage - rtDW_l.Saturation);
      rtDW_l.Integrator_PrevResetState = (int8_T)rtb_LogicalOperator;
    }

    /* Update for UnitDelay: '<S7>/UD'
     *
     * Block description for '<S7>/UD':
     *
     *  Store in Global RAM
     */
    rtDW_l.UD_DSTATE = rtb_Integrator;

    /* Update for UnitDelay: '<S3>/Unit Delay' incorporates:
     *  Outport: '<Root>/Vnx_asw_soc_percent'
     */
    rtDW_l.UnitDelay_DSTATE = rtVnx_asw_soc_percent;
  }

  /* End of Inport: '<Root>/asw_batt_soc_volt_based_est_enable' */
  /* End of Outputs for SubSystem: '<Root>/asw_batt_soc_volt_based_est_100ms' */
  if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
    /* Outport: '<Root>/Vxx_asw_filtered_voltage_derivative' */
    rtVxx_asw_filtered_voltage_deri = rtDW_l.Diff;

    /* Outport: '<Root>/Vxx_asw_filtered_voltage' */
    rtVxx_asw_filtered_voltage = rtVbx_asw_chem_lipo ? rtDW_l.Saturation :
      rtDW_l.slope_fast;               /* HAND EDIT 1: 5 s average */
  }

  rate_scheduler();
}

/* Model initialize function */
void asw_batt_soc_vol_based_est_V003_initialize(void)
{
  /* SystemInitialize for Enabled SubSystem: '<Root>/asw_batt_soc_volt_based_est_100ms' */
  /* Start for Probe: '<S8>/Probe' */
  rtDW_l.Probe[0] = 1.0F;
  rtDW_l.Probe[1] = 0.0F;

  /* InitializeConditions for DiscreteIntegrator: '<S14>/Integrator' */
  rtDW_l.Integrator_IC_LOADING = 1U;

  /* SystemInitialize for Chart: '<S1>/ocv_based_soc' */
  rtDW_l.del_v_thr = 0.0012F;

  /* End of SystemInitialize for SubSystem: '<Root>/asw_batt_soc_volt_based_est_100ms' */
}

/*
 * File trailer for generated code.
 *
 * [EOF]
 */
