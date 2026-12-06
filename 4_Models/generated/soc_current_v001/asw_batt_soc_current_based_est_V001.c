/*
 * File: asw_batt_soc_current_based_est_V001.c
 *
 * Code generated for Simulink model 'asw_batt_soc_current_based_est_V001'.
 *
 * Model version                  : 9.191
 * Simulink Coder version         : 24.1 (R2024a) 19-Nov-2023
 * C/C++ source code generated on : Tue Jun 23 06:49:57 2026
 *
 * Target selection: ert.tlc
 * Embedded hardware selection: ARM Compatible->ARM Cortex-M
 * Code generation objectives:
 *    1. Execution efficiency
 *    2. RAM efficiency
 * Validation result: Not run
 */

#include "asw_batt_soc_current_based_est_V001.h"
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
static void socfromocv(real32_T rtasw_batt_soc_current__u_Vcell, real32_T
  *rtasw_batt_soc_current_ba_y_soc);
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

/* Output and update for function-call system: '<S12>/socfromocv' */
static void socfromocv(real32_T rtasw_batt_soc_current__u_Vcell, real32_T
  *rtasw_batt_soc_current_ba_y_soc)
{
  /* Lookup_n-D: '<S25>/ocv_soc' */
  *rtasw_batt_soc_current_ba_y_soc = look1_iflf_binlx
    (rtasw_batt_soc_current__u_Vcell, rtConstP.pooled5, rtConstP.pooled4, 110U);
}

/* Model step function */
void asw_batt_soc_current_based_est_V001_step(void)
{
  int32_T tmp;
  real32_T rtb_Max;
  real32_T rtb_Subtract;
  real32_T rtb_Switch1;
  real32_T rtb_Switch2;
  real32_T rtb_TSamp;
  real32_T rtb_abs_voltage;
  boolean_T guard1;
  boolean_T rtb_Compare_i;
  boolean_T rtb_LogicalOperator;
  boolean_T rtb_OR1;

  /* Outputs for Enabled SubSystem: '<Root>/asw_batt_soc_current_based_est_100ms' incorporates:
   *  EnablePort: '<S1>/asw_batt_soc_volt_based_est_enable'
   */
  /* Inport: '<Root>/asw_batt_soc_current_based_est_enable' */
  if (rtasw_batt_soc_current_based_es > 0.0F) {
    if (!rtDW_l.asw_batt_soc_current_based_est_) {
      /* Enable for DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter_SYSTEM_ENABLE = 1U;

      /* Enable for DiscreteIntegrator: '<S6>/Integrator' */
      rtDW_l.Integrator_SYSTEM_ENABLE = 1U;
      rtDW_l.asw_batt_soc_current_based_est_ = true;
    }

    if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
      /* Logic: '<S14>/Logical Operator' incorporates:
       *  Constant: '<S14>/Time constant'
       *  Constant: '<S18>/Constant'
       *  RelationalOperator: '<S18>/Compare'
       *  Sum: '<S14>/Sum1'
       */
      rtb_LogicalOperator = ((real32_T)(1.02 - rtDW_l.Probe[0]) <= 0.0F);

      /* DiscreteIntegrator: '<S20>/Integrator' incorporates:
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       */
      if (rtDW_l.Integrator_IC_LOADING != 0) {
        rtDW_l.Integrator_DSTATE = rtVxx_bsw_batt_voltage;
      }

      if (rtb_LogicalOperator || (rtDW_l.Integrator_PrevResetState != 0)) {
        rtDW_l.Integrator_DSTATE = rtVxx_bsw_batt_voltage;
      }

      /* Saturate: '<S20>/Saturation' incorporates:
       *  DiscreteIntegrator: '<S20>/Integrator'
       */
      rtDW_l.Saturation = rtDW_l.Integrator_DSTATE;

      /* Lookup_n-D: '<S1>/ocv_soc' incorporates:
       *  Saturate: '<S20>/Saturation'
       */
      rtDW_l.ocv_soc = look1_iflf_binlx(rtDW_l.Saturation, rtConstP.pooled5,
        rtConstP.pooled4, 110U);
    }

    /* SampleTimeMath: '<S13>/TSamp' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_voltage'
     *
     * About '<S13>/TSamp':
     *  y = u * K where K = 1 / ( w * Ts )
     *   */
    rtb_TSamp = rtVxx_bsw_batt_voltage * 10.0F;

    /* Abs: '<S1>/abs_voltage' incorporates:
     *  Sum: '<S13>/Diff'
     *  UnitDelay: '<S13>/UD'
     *
     * Block description for '<S13>/Diff':
     *
     *  Add in CPU
     *
     * Block description for '<S13>/UD':
     *
     *  Store in Global RAM
     */
    rtb_abs_voltage = fabsf(rtb_TSamp - rtDW_l.UD_DSTATE);

    /* Chart: '<S1>/ocv_based_soc' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_voltage'
     */
    if (rtDW_l.is_active_c3_asw_batt_soc_curre == 0U) {
      rtDW_l.is_active_c3_asw_batt_soc_curre = 1U;
      rtDW_l.is_c3_asw_batt_soc_current_base = IN_INITIALIZATION;

      /* Outport: '<Root>/Vnx_asw_soc_est_state' */
      rtVnx_asw_soc_est_state = 1U;
      rtDW_l.del_v_thr = 0.0012F;

      /* Outputs for Function Call SubSystem: '<S12>/socfromocv' */
      socfromocv(rtVxx_bsw_batt_voltage, &rtDW_l.soc);

      /* End of Outputs for SubSystem: '<S12>/socfromocv' */
    } else {
      guard1 = false;
      switch (rtDW_l.is_c3_asw_batt_soc_current_base) {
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
          rtDW_l.is_c3_asw_batt_soc_current_base = IN_REST_STATE;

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
          rtDW_l.is_c3_asw_batt_soc_current_base = IN_REST_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 2U;
        } else if (rtb_abs_voltage >= rtDW_l.del_v_thr) {
          rtDW_l.is_c3_asw_batt_soc_current_base = IN_ACTIVE_STATE;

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
          rtDW_l.is_c3_asw_batt_soc_current_base = IN_ACTIVE_STATE;

          /* Outport: '<Root>/Vnx_asw_soc_est_state' */
          rtVnx_asw_soc_est_state = 3U;
          rtDW_l.count = 0.1F;
        } else {
          /* Outputs for Function Call SubSystem: '<S12>/socfromocv' */
          socfromocv(rtVxx_bsw_batt_voltage, &rtDW_l.soc);

          /* End of Outputs for SubSystem: '<S12>/socfromocv' */
        }
        break;
      }

      if (guard1) {
        rtDW_l.is_c3_asw_batt_soc_current_base = IN_ACTIVE_STATE;
        rtDW_l.count += 0.1F;
      }
    }

    /* End of Chart: '<S1>/ocv_based_soc' */

    /* Logic: '<S1>/OR1' incorporates:
     *  Constant: '<S2>/Constant'
     *  Constant: '<S3>/Constant'
     *  Outport: '<Root>/Vnx_asw_soc_est_state'
     *  RelationalOperator: '<S2>/Compare'
     *  RelationalOperator: '<S3>/Compare'
     */
    rtb_OR1 = ((rtVnx_asw_soc_est_state == 1) || (rtVnx_asw_soc_est_state == 2));

    /* RelationalOperator: '<S8>/Compare' incorporates:
     *  Constant: '<S8>/Constant'
     *  Inport: '<Root>/Vnx_asw_batt_stt'
     */
    rtb_Compare_i = (rtVnx_asw_batt_stt == 3);

    /* Switch: '<S1>/Offset_rem' incorporates:
     *  Constant: '<S1>/flush_to_Zero'
     *  Constant: '<S7>/Constant'
     *  Constant: '<S9>/Constant'
     *  Inport: '<Root>/Vnx_asw_batt_stt'
     *  Inport: '<Root>/Vxx_bsw_batt_current'
     *  Logic: '<S1>/OR'
     *  RelationalOperator: '<S7>/Compare'
     *  RelationalOperator: '<S9>/Compare'
     */
    if ((rtVnx_asw_batt_stt == 2) || rtb_Compare_i || (rtVnx_asw_batt_stt == 0))
    {
      rtb_abs_voltage = rtVxx_bsw_batt_current;
    } else {
      rtb_abs_voltage = 0.0F;
    }

    /* Product: '<S1>/Divide' incorporates:
     *  Gain: '<S1>/AMP_to_AH'
     *  Inport: '<Root>/Vxx_bsw_batt_capacity_soc_est'
     *  Switch: '<S1>/Offset_rem'
     */
    rtb_abs_voltage = 0.027777778F * rtb_abs_voltage /
      rtVxx_bsw_batt_capacity_soc_est;

    /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
    if (rtDW_l.Coulomb_Counter_SYSTEM_ENABLE != 0) {
      if (rtDW_l.Coulomb_Counter_IC_LOADING != 0) {
        rtDW_l.Coulomb_Counter_DSTATE = rtDW_l.soc;
        if (rtDW_l.Coulomb_Counter_DSTATE > 100.0F) {
          rtDW_l.Coulomb_Counter_DSTATE = 100.0F;
        } else if (rtDW_l.Coulomb_Counter_DSTATE < 0.0F) {
          rtDW_l.Coulomb_Counter_DSTATE = 0.0F;
        }
      }

      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = rtDW_l.Coulomb_Counter_DSTATE;
    } else if (rtb_OR1 || (rtDW_l.Coulomb_Counter_PrevResetState != 0)) {
      rtDW_l.Coulomb_Counter_DSTATE = rtDW_l.soc;
      if (rtDW_l.Coulomb_Counter_DSTATE > 100.0F) {
        rtDW_l.Coulomb_Counter_DSTATE = 100.0F;
      } else if (rtDW_l.Coulomb_Counter_DSTATE < 0.0F) {
        rtDW_l.Coulomb_Counter_DSTATE = 0.0F;
      }

      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = rtDW_l.Coulomb_Counter_DSTATE;
    } else {
      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = 0.05F * rtb_abs_voltage +
        rtDW_l.Coulomb_Counter_DSTATE;
    }

    if (rtDW_l.Coulomb_Counter > 100.0F) {
      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = 100.0F;
    } else if (rtDW_l.Coulomb_Counter < 0.0F) {
      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = 0.0F;
    }

    /* End of DiscreteIntegrator: '<S1>/Coulomb_Counter' */

    /* Sum: '<S6>/Subtract' incorporates:
     *  UnitDelay: '<S6>/Unit Delay1'
     */
    rtb_Subtract = rtDW_l.Integrator - rtDW_l.Coulomb_Counter;

    /* Switch: '<S6>/Switch1' incorporates:
     *  Abs: '<S21>/Abs'
     *  Constant: '<S22>/Constant'
     *  Constant: '<S23>/Constant'
     *  Constant: '<S24>/Constant'
     *  Gain: '<S6>/Gain1'
     *  Gain: '<S6>/Gain10'
     *  Gain: '<S6>/Gain3'
     *  Gain: '<S6>/Gain9'
     *  Logic: '<S21>/AND'
     *  Logic: '<S21>/OR1'
     *  RelationalOperator: '<S22>/Compare'
     *  RelationalOperator: '<S23>/Compare'
     *  RelationalOperator: '<S24>/Compare'
     *  Switch: '<S6>/Switch2'
     */
    if (((rtDW_l.Coulomb_Counter > 95.0F) || (rtDW_l.Coulomb_Counter < 5.0F)) &&
        (fabsf(rtb_Subtract) > 1.0F)) {
      rtb_Switch1 = 8.0F * rtb_abs_voltage;
      rtb_Switch2 = 0.125F * rtb_abs_voltage;
    } else {
      rtb_Switch1 = 2.0F * rtb_abs_voltage;
      rtb_Switch2 = 0.5F * rtb_abs_voltage;
    }

    /* End of Switch: '<S6>/Switch1' */

    /* Switch: '<S6>/Switch' incorporates:
     *  Signum: '<S6>/Sign'
     */
    if (rtb_Compare_i) {
      /* Signum: '<S6>/Sign' */
      if (rtb_Subtract < 0.0F) {
        tmp = -1;
      } else {
        tmp = (rtb_Subtract > 0.0F);
      }

      /* MultiPortSwitch: '<S6>/Multiport Switch1' incorporates:
       *  Bias: '<S6>/Add Constant'
       *  Signum: '<S6>/Sign'
       */
      switch (tmp + 1) {
       case 0:
        break;

       case 1:
        rtb_Switch1 = rtb_abs_voltage;
        break;

       default:
        rtb_Switch1 = rtb_Switch2;
        break;
      }

      /* End of MultiPortSwitch: '<S6>/Multiport Switch1' */
    } else {
      if (rtb_Subtract < 0.0F) {
        /* Signum: '<S6>/Sign' */
        tmp = -1;
      } else {
        /* Signum: '<S6>/Sign' */
        tmp = (rtb_Subtract > 0.0F);
      }

      /* MultiPortSwitch: '<S6>/Multiport Switch' incorporates:
       *  Bias: '<S6>/Add Constant'
       *  Signum: '<S6>/Sign'
       */
      switch (tmp + 1) {
       case 0:
        rtb_Switch1 = rtb_Switch2;
        break;

       case 1:
        rtb_Switch1 = rtb_abs_voltage;
        break;
      }

      /* End of MultiPortSwitch: '<S6>/Multiport Switch' */
    }

    /* End of Switch: '<S6>/Switch' */

    /* DiscreteIntegrator: '<S6>/Integrator' */
    if (rtDW_l.Integrator_SYSTEM_ENABLE != 0) {
      /* DiscreteIntegrator: '<S6>/Integrator' */
      rtDW_l.Integrator = rtDW_l.Integrator_DSTATE_k;
    } else {
      /* DiscreteIntegrator: '<S6>/Integrator' */
      rtDW_l.Integrator = 0.05F * rtb_Switch1 + rtDW_l.Integrator_DSTATE_k;
    }

    if (rtDW_l.Integrator > 100.0F) {
      /* DiscreteIntegrator: '<S6>/Integrator' */
      rtDW_l.Integrator = 100.0F;
    } else if (rtDW_l.Integrator < 0.0F) {
      /* DiscreteIntegrator: '<S6>/Integrator' */
      rtDW_l.Integrator = 0.0F;
    }

    /* End of DiscreteIntegrator: '<S6>/Integrator' */

    /* Outport: '<Root>/Vnx_asw_soc_percent' incorporates:
     *  Saturate: '<S1>/soc_c_saturation'
     */
    rtVnx_asw_soc_percent = (uint8_T)ceilf(rtDW_l.Integrator);

    /* RelationalOperator: '<S5>/Relational Operator' incorporates:
     *  Outport: '<Root>/Vnx_asw_soc_percent'
     *  UnitDelay: '<S5>/Unit Delay'
     */
    rtb_Compare_i = (rtVnx_asw_soc_percent != rtDW_l.UnitDelay_DSTATE);

    /* Chart: '<S1>/cycle_count' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_capacity_cyclecount'
     */
    if (rtDW_l.is_active_c1_asw_batt_soc_curre == 0U) {
      rtDW_l.is_active_c1_asw_batt_soc_curre = 1U;
      rtDW_l.is_c1_asw_batt_soc_current_base = IN_INITIALIZATION_AND_RESET;

      /* Outport: '<Root>/Vxx_asw_cycle_count' */
      rtVxx_asw_cycle_count = 1.0F;
    } else if (rtDW_l.is_c1_asw_batt_soc_current_base == IN_CAPACITY_SUMMATION)
    {
      if (rtb_Compare_i) {
        rtDW_l.Vxx_asw_capacity_sum += rtVxx_bsw_batt_capacity_cycleco / 100.0F;
      } else if (rtDW_l.Vxx_asw_capacity_sum >= 2.0F *
                 rtVxx_bsw_batt_capacity_cycleco) {
        rtDW_l.is_c1_asw_batt_soc_current_base = IN_INITIALIZATION_AND_RESET;

        /* Outport: '<Root>/Vxx_asw_cycle_count' */
        rtVxx_asw_cycle_count = rtVxx_asw_cycle_count + 1.0F;
      }

      /* case IN_INITIALIZATION_AND_RESET: */
    } else if (rtb_Compare_i) {
      rtDW_l.is_c1_asw_batt_soc_current_base = IN_CAPACITY_SUMMATION;
      rtDW_l.Vxx_asw_capacity_sum = rtVxx_bsw_batt_capacity_cycleco / 100.0F;
    }

    /* End of Chart: '<S1>/cycle_count' */
    if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
      /* SampleTimeMath: '<S11>/TSamp'
       *
       * About '<S11>/TSamp':
       *  y = u * K where K = 1 / ( w * Ts )
       *  Multiplication by K = weightedTsampQuantized is being
       *  done implicitly by changing the scaling of the input signal.
       *  No work needs to be done here.  Downstream blocks may need
       *  to do work to handle the scaling of the output; this happens
       *  automatically.
       *   */
      rtb_Max = rtDW_l.Saturation;

      /* Sum: '<S11>/Diff' incorporates:
       *  SampleTimeMath: '<S11>/TSamp'
       *  UnitDelay: '<S11>/UD'
       *
       * About '<S11>/TSamp':
       *  y = u * K where K = 1 / ( w * Ts )
       *  Multiplication by K = weightedTsampQuantized is being
       *  done implicitly by changing the scaling of the input signal.
       *  No work needs to be done here.  Downstream blocks may need
       *  to do work to handle the scaling of the output; this happens
       *  automatically.
       *   *
       * Block description for '<S11>/Diff':
       *
       *  Add in CPU
       *
       * Block description for '<S11>/UD':
       *
       *  Store in Global RAM
       */
      rtDW_l.Diff = rtDW_l.Saturation - rtDW_l.UD_DSTATE_i;

      /* Update for DiscreteIntegrator: '<S20>/Integrator' incorporates:
       *  Constant: '<S14>/Time constant'
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       *  MinMax: '<S14>/Max'
       *  Product: '<S4>/1//T'
       *  Sum: '<S4>/Sum1'
       */
      rtDW_l.Integrator_IC_LOADING = 0U;
      rtDW_l.Integrator_DSTATE += 1.0F / (real32_T)fmax(rtDW_l.Probe[0], 1.02) *
        (rtVxx_bsw_batt_voltage - rtDW_l.Saturation);
      rtDW_l.Integrator_PrevResetState = (int8_T)rtb_LogicalOperator;
    }

    /* Update for UnitDelay: '<S13>/UD'
     *
     * Block description for '<S13>/UD':
     *
     *  Store in Global RAM
     */
    rtDW_l.UD_DSTATE = rtb_TSamp;

    /* Update for DiscreteIntegrator: '<S1>/Coulomb_Counter' */
    rtDW_l.Coulomb_Counter_SYSTEM_ENABLE = 0U;
    rtDW_l.Coulomb_Counter_IC_LOADING = 0U;
    rtDW_l.Coulomb_Counter_DSTATE = 0.05F * rtb_abs_voltage +
      rtDW_l.Coulomb_Counter;
    if (rtDW_l.Coulomb_Counter_DSTATE > 100.0F) {
      rtDW_l.Coulomb_Counter_DSTATE = 100.0F;
    } else if (rtDW_l.Coulomb_Counter_DSTATE < 0.0F) {
      rtDW_l.Coulomb_Counter_DSTATE = 0.0F;
    }

    rtDW_l.Coulomb_Counter_PrevResetState = (int8_T)rtb_OR1;

    /* End of Update for DiscreteIntegrator: '<S1>/Coulomb_Counter' */

    /* Update for DiscreteIntegrator: '<S6>/Integrator' */
    rtDW_l.Integrator_SYSTEM_ENABLE = 0U;
    rtDW_l.Integrator_DSTATE_k = 0.05F * rtb_Switch1 + rtDW_l.Integrator;
    if (rtDW_l.Integrator_DSTATE_k > 100.0F) {
      rtDW_l.Integrator_DSTATE_k = 100.0F;
    } else if (rtDW_l.Integrator_DSTATE_k < 0.0F) {
      rtDW_l.Integrator_DSTATE_k = 0.0F;
    }

    /* End of Update for DiscreteIntegrator: '<S6>/Integrator' */

    /* Update for UnitDelay: '<S5>/Unit Delay' incorporates:
     *  Outport: '<Root>/Vnx_asw_soc_percent'
     */
    rtDW_l.UnitDelay_DSTATE = rtVnx_asw_soc_percent;
    if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
      /* Update for UnitDelay: '<S11>/UD'
       *
       * Block description for '<S11>/UD':
       *
       *  Store in Global RAM
       */
      rtDW_l.UD_DSTATE_i = rtb_Max;
    }
  } else if (rtDW_l.asw_batt_soc_current_based_est_) {
    /* Disable for DiscreteIntegrator: '<S1>/Coulomb_Counter' */
    rtDW_l.Coulomb_Counter_DSTATE = rtDW_l.Coulomb_Counter;

    /* Disable for DiscreteIntegrator: '<S6>/Integrator' */
    rtDW_l.Integrator_DSTATE_k = rtDW_l.Integrator;
    rtDW_l.asw_batt_soc_current_based_est_ = false;
  }

  /* End of Inport: '<Root>/asw_batt_soc_current_based_est_enable' */
  /* End of Outputs for SubSystem: '<Root>/asw_batt_soc_current_based_est_100ms' */
  if (rtM_j->Timing.TaskCounters.TID[1] == 0) {
    /* Outport: '<Root>/Vxx_asw_filtered_voltage_derivative' */
    rtVxx_asw_filtered_voltage_deri = rtDW_l.Diff;

    /* Outport: '<Root>/Vxx_asw_filtered_voltage' */
    rtVxx_asw_filtered_voltage = rtDW_l.Saturation;
  }

  rate_scheduler();
}

/* Model initialize function */
void asw_batt_soc_current_based_est_V001_initialize(void)
{
  /* SystemInitialize for Enabled SubSystem: '<Root>/asw_batt_soc_current_based_est_100ms' */
  /* Start for Probe: '<S14>/Probe' */
  rtDW_l.Probe[0] = 1.0F;
  rtDW_l.Probe[1] = 0.0F;

  /* InitializeConditions for DiscreteIntegrator: '<S20>/Integrator' */
  rtDW_l.Integrator_IC_LOADING = 1U;

  /* InitializeConditions for DiscreteIntegrator: '<S1>/Coulomb_Counter' */
  rtDW_l.Coulomb_Counter_IC_LOADING = 1U;

  /* SystemInitialize for Chart: '<S1>/ocv_based_soc' */
  rtDW_l.del_v_thr = 0.0012F;

  /* End of SystemInitialize for SubSystem: '<Root>/asw_batt_soc_current_based_est_100ms' */
}

/*
 * File trailer for generated code.
 *
 * [EOF]
 */
