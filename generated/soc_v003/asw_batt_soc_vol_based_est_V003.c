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

/* Exported data definition */

/* Data with Exported storage */
uint8_T rtVnx_asw_soc_est_state;       /* '<Root>/Vnx_asw_soc_est_state' */
uint8_T rtVnx_asw_soc_percent;         /* '<Root>/Vnx_asw_soc_percent' */
real32_T rtVxx_asw_cycle_count;        /* '<Root>/Vxx_asw_cycle_count' */
real32_T rtVxx_asw_filtered_voltage;   /* '<Root>/Vxx_asw_filtered_voltage' */
real32_T rtVxx_asw_filtered_voltage_deri;
                              /* '<Root>/Vxx_asw_filtered_voltage_derivative' */

/* Block signals and states (default storage) */
DW_l5 rtDW_l;

/* Real-time model */
static RT_MODEL_d rtM_j_;
RT_MODEL_d *const rtM_j = &rtM_j_;
static real32_T look1_iflf_binlx(real32_T u0, const real32_T bp0[], const
  real32_T table[], uint32_T maxIndex);
static void socfromocv(real32_T rtasw_batt_soc_vol_base_u_Vcell, real32_T
  *rtasw_batt_soc_vol_based__y_soc);
static void rate_scheduler(void);
static real32_T look1_iflf_binlx(real32_T u0, const real32_T bp0[], const
  real32_T table[], uint32_T maxIndex)
{
  real32_T frac;
  real32_T yL_0d0;
  uint32_T iLeft;

  /* Column-major Lookup 1-D
     Search method: 'binary'
     Use previous index: 'off'
     Interpolation method: 'Linear point-slope'
     Extrapolation method: 'Linear'
     Use last breakpoint for index at or above upper limit: 'off'
     Remove protection against out-of-range input in generated code: 'off'
   */
  /* Prelookup - Index and Fraction
     Index Search method: 'binary'
     Extrapolation method: 'Linear'
     Use previous index: 'off'
     Use last breakpoint for index at or above upper limit: 'off'
     Remove protection against out-of-range input in generated code: 'off'
   */
  if (u0 <= bp0[0U]) {
    iLeft = 0U;
    frac = (u0 - bp0[0U]) / (bp0[1U] - bp0[0U]);
  } else if (u0 < bp0[maxIndex]) {
    uint32_T bpIdx;
    uint32_T iRght;

    /* Binary Search */
    bpIdx = maxIndex >> 1U;
    iLeft = 0U;
    iRght = maxIndex;
    while (iRght - iLeft > 1U) {
      if (u0 < bp0[bpIdx]) {
        iRght = bpIdx;
      } else {
        iLeft = bpIdx;
      }

      bpIdx = (iRght + iLeft) >> 1U;
    }

    frac = (u0 - bp0[iLeft]) / (bp0[iLeft + 1U] - bp0[iLeft]);
  } else {
    iLeft = maxIndex - 1U;
    frac = (u0 - bp0[maxIndex - 1U]) / (bp0[maxIndex] - bp0[maxIndex - 1U]);
  }

  /* Column-major Interpolation 1-D
     Interpolation method: 'Linear point-slope'
     Use last breakpoint for index at or above upper limit: 'off'
     Overflow mode: 'wrapping'
   */
  yL_0d0 = table[iLeft];
  return (table[iLeft + 1U] - yL_0d0) * frac + yL_0d0;
}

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
  *rtasw_batt_soc_vol_based__y_soc = look1_iflf_binlx
    (rtasw_batt_soc_vol_base_u_Vcell, rtConstP.pooled5, rtConstP.pooled4, 110U);
}

/* Model step function */
void asw_batt_soc_vol_based_est_V003_step(void)
{
  real32_T rtb_Integrator;
  real32_T rtb_abs_voltage;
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
      rtDW_l.AvoidDividebyZero = (real32_T)fmax(rtDW_l.Probe[0], 1.02);

      /* Logic: '<S8>/Logical Operator' incorporates:
       *  Constant: '<S12>/Constant'
       *  Constant: '<S8>/Time constant'
       *  RelationalOperator: '<S12>/Compare'
       *  Sum: '<S8>/Sum1'
       */
      rtb_LogicalOperator = ((real32_T)(1.02 - rtDW_l.Probe[0]) <= 0.0F);

      /* DiscreteIntegrator: '<S14>/Integrator' incorporates:
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       */
      if (rtDW_l.Integrator_IC_LOADING != 0) {
        rtDW_l.Integrator_DSTATE = rtVxx_bsw_batt_voltage;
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
      rtDW_l.ocv_soc = look1_iflf_binlx(rtDW_l.Saturation, rtConstP.pooled5,
        rtConstP.pooled4, 110U);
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
          socfromocv(rtVxx_bsw_batt_voltage, &rtDW_l.soc);

          /* End of Outputs for SubSystem: '<S6>/socfromocv' */
        }
        break;
      }

      if (guard1) {
        rtDW_l.is_c3_asw_batt_soc_vol_based_es = IN_ACTIVE_STATE;
        rtDW_l.count += 0.1F;
      }
    }

    /* End of Chart: '<S1>/ocv_based_soc' */

    /* Saturate: '<S1>/SOC_saturation' */
    if (rtDW_l.soc > 100.0F) {
      rtb_abs_voltage = 100.0F;
    } else if (rtDW_l.soc < 0.0F) {
      rtb_abs_voltage = 0.0F;
    } else {
      rtb_abs_voltage = rtDW_l.soc;
    }

    /* Outport: '<Root>/Vnx_asw_soc_percent' incorporates:
     *  Saturate: '<S1>/SOC_saturation'
     */
    rtVnx_asw_soc_percent = (uint8_T)ceilf(rtb_abs_voltage);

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
      rtDW_l.Diff = rtDW_l.Saturation - rtDW_l.UD_DSTATE_i;

      /* Update for DiscreteIntegrator: '<S14>/Integrator' incorporates:
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       *  Product: '<S2>/1//T'
       *  Sum: '<S2>/Sum1'
       */
      rtDW_l.Integrator_IC_LOADING = 0U;
      rtDW_l.Integrator_DSTATE += 1.0F / rtDW_l.AvoidDividebyZero *
        (rtVxx_bsw_batt_voltage - rtDW_l.Saturation);
      rtDW_l.Integrator_PrevResetState = (int8_T)rtb_LogicalOperator;

      /* Update for UnitDelay: '<S5>/UD' incorporates:
       *  SampleTimeMath: '<S5>/TSamp'
       *
       * About '<S5>/TSamp':
       *  y = u * K where K = 1 / ( w * Ts )
       *  Multiplication by K = weightedTsampQuantized is being
       *  done implicitly by changing the scaling of the input signal.
       *  No work needs to be done here.  Downstream blocks may need
       *  to do work to handle the scaling of the output; this happens
       *  automatically.
       *   *
       * Block description for '<S5>/UD':
       *
       *  Store in Global RAM
       */
      rtDW_l.UD_DSTATE_i = rtDW_l.Saturation;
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
    rtVxx_asw_filtered_voltage = rtDW_l.Saturation;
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
