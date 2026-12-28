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

/* IBIS HAND EDIT. Preserve this integration when replacing the Simulink export. */
#include "../../bms/bms_models.h"
#if BMS_CURRENT_SENSING
/*
 * CurrentSoc_Step(filtered mean, pack current, resistance, capacity, time)
 *   -> subtract I*R per cell using the latest measured current
 *   -> integrate measured A (average across a short gap) in V001_step
 *   -> publish SocOutput. BatteryState_Step gets instantaneous A separately.
 *
 * Only the selected estimator is compiled, so the ports need no aliases.
 */
#define CHARGE_GAP_TICKS (12000u) /* integrate a gap of at most 120 s, ticks of 10 ms */
#define CUR_REST_TIME_S (1800.0F) /* 30 min for OCV correction */
#define CUR_REST_DELTA_V (0.0012F) /* 1.2 mV stability criterion */
#include "asw_batt_soc_current_based_est_V001.h"
#include "rtwtypes.h"
#include "../../bms/bms_ocv.h"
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
 * 1. Rest (the OCV correction) is 30 min under CUR_REST_A, not a steady voltage. A
 *    steady load on the flat part of the curve used to pass as rest and reset the
 *    coulomb counter to the loaded voltage, and ADC noise kept ending a true rest.
 * 2. Currents under the CC3 offset are not integrated.
 * 3. The step length is an input, so the slower Sleep poll integrates correctly.
 * 4. At rest the displayed SOC converges slowly to the OCV-corrected counter; it
 *    used to move only while current flowed.
 * 5. Full: in Charge, at the top of the OCV curve, with the current tapered under
 *    C/20, the pack is 100 %. Empty: in Discharge at the bottom of the curve the
 *    counter is drawn to 0 %.
 * 6. The display starts at the OCV value (the wrapper used to patch it in).
 * 7. Display hysteresis.
 * 8. The charge is summed without rounding loss: a step of 0.1 s at 1 A is 0.0001 %, and
 *    a float near 100 % drops up to 6 % of that. Charge counts in every battery state.
 * 9. Cycle count: the charge that really went in and out, Ah, not the changes of the
 *    displayed SOC (an OCV correction is no cycling). The rule is the same: twice the
 *    capacity is one cycle. What is over goes into the next cycle.
 */
#define CUR_DEADBAND_A       (0.1F)    /* A: CC3 offset, not integrated                  */
#define CUR_REST_A           (0.5F)    /* A: at most this for rest                       */
#define SOC_REST_RATE        (0.01F)   /* %/s: display to counter at rest                */
#define SOC_FULL_RATE        (0.06F)   /* %/s: counter to 100 % once full is detected    */
#define SOC_FULL_OCV         (99.0F)   /* %: top of the OCV curve                        */
#define SOC_FULL_TAPER_C     (0.05F)   /* C/20                                           */
#define SOC_EMPTY_OCV        (1.0F)    /* %: bottom of the OCV curve                     */
#define SOC_EMPTY_RATE       (0.2F)    /* %/s                                            */
#define SOC_DISPLAY_HYST     (0.55F)   /* % change needed before the display moves       */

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
static void socfromocv(real32_T rtasw_batt_soc_current__u_Vcell, real32_T
  *rtasw_batt_soc_current_ba_y_soc);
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

/* HAND EDIT 8: *sum += add, and keep what the float could not hold for the next time. */
static void addexact(real32_T *sum, real32_T *rem, real32_T add)
{
  real32_T part = add + *rem;
  real32_T next = *sum + part;
  *rem = part - (next - *sum);
  *sum = next;
}

/* Output and update for function-call system: '<S12>/socfromocv' */
static void socfromocv(real32_T rtasw_batt_soc_current__u_Vcell, real32_T
  *rtasw_batt_soc_current_ba_y_soc)
{
  /* Lookup_n-D: '<S25>/ocv_soc' */
  *rtasw_batt_soc_current_ba_y_soc = BmsOcv_Percent(rtasw_batt_soc_current__u_Vcell);
}

/* Model step function */
void asw_batt_soc_current_based_est_V001_step(void)
{
  int32_T tmp;
  real32_T rtb_Max;
  real32_T rtb_Subtract;
  real32_T rtb_Switch1;
  real32_T rtb_Switch2;
  real32_T rtb_abs_voltage;
  boolean_T guard1;
  boolean_T rtb_Compare_i;
  boolean_T rtb_LogicalOperator = false; /* default until the filter sub-rate runs */
  boolean_T rtb_OR1;
  boolean_T rtb_full;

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
      rtb_LogicalOperator = ((1.02F - rtDW_l.Probe[0]) <= 0.0F);

      /* DiscreteIntegrator: '<S20>/Integrator' incorporates:
       *  Inport: '<Root>/Vxx_bsw_batt_voltage'
       */
      if (rtDW_l.Integrator_IC_LOADING != 0) {
        rtDW_l.Integrator_DSTATE = rtVxx_bsw_batt_voltage;
        rtDW_l.UD_DSTATE_i = rtVxx_bsw_batt_voltage;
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
      rtDW_l.ocv_soc = BmsOcv_Percent(rtDW_l.Saturation);
    }

    /* SampleTimeMath: '<S13>/TSamp' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_voltage'
     *
     * About '<S13>/TSamp':
     *  y = u * K where K = 1 / ( w * Ts )
     *   */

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
    rtb_abs_voltage = 0.0F;
    if (fabsf(rtVxx_bsw_batt_current) > CUR_REST_A) {/* HAND EDIT 1 */
      rtb_abs_voltage = 1.0F;
      rtDW_l.count = 0.0F;
    }

    /* Chart: '<S1>/ocv_based_soc' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_voltage'
     */
    if (rtDW_l.is_active_c3_asw_batt_soc_curre == 0U) {
      rtDW_l.is_active_c3_asw_batt_soc_curre = 1U;
      rtDW_l.is_c3_asw_batt_soc_current_base = IN_INITIALIZATION;

      /* Outport: '<Root>/Vnx_asw_soc_est_state' */
      rtVnx_asw_soc_est_state = 1U;
      rtDW_l.del_v_thr = CUR_REST_DELTA_V;

      /* Outputs for Function Call SubSystem: '<S12>/socfromocv' */
      socfromocv(rtVxx_bsw_batt_voltage, &rtDW_l.soc);

      /* End of Outputs for SubSystem: '<S12>/socfromocv' */
    } else {
      guard1 = false;
      switch (rtDW_l.is_c3_asw_batt_soc_current_base) {
       case IN_ACTIVE_STATE:
        /* Outport: '<Root>/Vnx_asw_soc_est_state' */
        rtVnx_asw_soc_est_state = 3U;
        if ((rtb_abs_voltage < rtDW_l.del_v_thr) && (rtDW_l.count < CUR_REST_TIME_S)) {
          rtDW_l.soc = rtDW_l.ocv_soc;
          guard1 = true;
        } else if ((rtb_abs_voltage <= rtDW_l.del_v_thr) && (rtDW_l.count >=
                    CUR_REST_TIME_S)) {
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
        rtDW_l.count += 0.1F * rtVxx_bsw_step_scale;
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
    rtb_abs_voltage = (fabsf(rtVxx_bsw_batt_current) > CUR_DEADBAND_A) ?
      rtVxx_bsw_batt_current * rtVxx_bsw_step_scale : 0.0F;/* HAND EDIT 2, 3, 8 */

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
      rtDW_l.Coulomb_Counter_Rem = 0.0F;
      rtDW_l.Integrator_DSTATE_k = rtDW_l.Coulomb_Counter;/* HAND EDIT 6 */
    } else if (rtb_OR1 || (rtDW_l.Coulomb_Counter_PrevResetState != 0)) {
      rtDW_l.Coulomb_Counter_DSTATE = rtDW_l.soc;
      if (rtDW_l.Coulomb_Counter_DSTATE > 100.0F) {
        rtDW_l.Coulomb_Counter_DSTATE = 100.0F;
      } else if (rtDW_l.Coulomb_Counter_DSTATE < 0.0F) {
        rtDW_l.Coulomb_Counter_DSTATE = 0.0F;
      }

      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = rtDW_l.Coulomb_Counter_DSTATE;
      rtDW_l.Coulomb_Counter_Rem = 0.0F;
    } else {
      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = rtDW_l.Coulomb_Counter_DSTATE;
      addexact(&rtDW_l.Coulomb_Counter, &rtDW_l.Coulomb_Counter_Rem, 0.05F *
               rtb_abs_voltage);       /* HAND EDIT 8 */
    }

    if (rtDW_l.Coulomb_Counter > 100.0F) {
      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = 100.0F;
    } else if (rtDW_l.Coulomb_Counter < 0.0F) {
      /* DiscreteIntegrator: '<S1>/Coulomb_Counter' */
      rtDW_l.Coulomb_Counter = 0.0F;
    }

    /* End of DiscreteIntegrator: '<S1>/Coulomb_Counter' */

    /* HAND EDIT 5: full and empty. */
    rtb_full = (rtb_Compare_i && (rtDW_l.ocv_soc >= SOC_FULL_OCV) &&
                (rtVxx_bsw_batt_current < SOC_FULL_TAPER_C *
                 rtVxx_bsw_batt_capacity_soc_est));
    if (rtb_full) {
      rtDW_l.Coulomb_Counter = fminf(rtDW_l.Coulomb_Counter + 0.1F *
        SOC_FULL_RATE * rtVxx_bsw_step_scale, 100.0F);
    } else if ((rtVnx_asw_batt_stt == 2) && (rtDW_l.ocv_soc <= SOC_EMPTY_OCV) &&
               (rtDW_l.Coulomb_Counter > rtDW_l.ocv_soc)) {
      rtDW_l.Coulomb_Counter = fmaxf(rtDW_l.Coulomb_Counter - 0.1F *
        SOC_EMPTY_RATE * rtVxx_bsw_step_scale, 0.0F);
    }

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

    /* HAND EDIT 4, 5: converge without a current to follow. */
    if (rtb_full || (rtVnx_asw_soc_est_state == 2)) {
      rtb_Switch2 = (rtb_full ? (2.0F * SOC_FULL_RATE) : SOC_REST_RATE) *
        rtVxx_bsw_step_scale;
      rtb_Switch1 = fmaxf(fminf(-10.0F * rtb_Subtract, rtb_Switch2),
                          -rtb_Switch2);
    }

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

    /* Outport: '<Root>/Vnx_asw_soc_percent' — hold at 99% until genuinely 100%
     * (4.20 V LiPo / 4.35 V LiHV) instead of ceilf() jumping early near 4.17 V. */
    if (rtDW_l.Integrator >= 99.99F) {
      rtVnx_asw_soc_percent = 100U;
    } else if (rtDW_l.Integrator <= 0.0F) {
      rtVnx_asw_soc_percent = 0U;
    } else if (fabsf(rtDW_l.Integrator - (real32_T)rtVnx_asw_soc_percent) >
               SOC_DISPLAY_HYST) {/* HAND EDIT 7 */
      rtVnx_asw_soc_percent = (rtDW_l.Integrator >= 99.0F) ? 99U : (uint8_T)
        (rtDW_l.Integrator + 0.5F);
    }

    /* Chart: '<S1>/cycle_count' incorporates:
     *  Inport: '<Root>/Vxx_bsw_batt_capacity_cyclecount'
     */
    if (rtDW_l.is_active_c1_asw_batt_soc_curre == 0U) {
      rtDW_l.is_active_c1_asw_batt_soc_curre = 1U;
      rtDW_l.is_c1_asw_batt_soc_current_base = IN_CAPACITY_SUMMATION;
      rtDW_l.Vxx_asw_capacity_sum = 0.0F;
      rtDW_l.Vxx_asw_capacity_rem = 0.0F;

      /* Outport: '<Root>/Vxx_asw_cycle_count' */
      rtVxx_asw_cycle_count = 1.0F;
    }

    /* HAND EDIT 9: rtb_abs_voltage is ten times this step's change, % */
    addexact(&rtDW_l.Vxx_asw_capacity_sum, &rtDW_l.Vxx_asw_capacity_rem, 0.001F *
             fabsf(rtb_abs_voltage) * rtVxx_bsw_batt_capacity_soc_est);
    if (rtDW_l.Vxx_asw_capacity_sum >= 2.0F * rtVxx_bsw_batt_capacity_cycleco) {
      rtDW_l.Vxx_asw_capacity_sum -= 2.0F * rtVxx_bsw_batt_capacity_cycleco;

      /* Outport: '<Root>/Vxx_asw_cycle_count' */
      rtVxx_asw_cycle_count = rtVxx_asw_cycle_count + 1.0F;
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
      rtDW_l.Integrator_DSTATE += 1.0F / fmaxf(rtDW_l.Probe[0], 1.02F) *
        (rtVxx_bsw_batt_voltage - rtDW_l.Saturation);
      rtDW_l.Integrator_PrevResetState = (int8_T)rtb_LogicalOperator;
    }

    /* Update for UnitDelay: '<S13>/UD'
     *
     * Block description for '<S13>/UD':
     *
     *  Store in Global RAM
     */

    /* Update for DiscreteIntegrator: '<S1>/Coulomb_Counter' */
    rtDW_l.Coulomb_Counter_SYSTEM_ENABLE = 0U;
    rtDW_l.Coulomb_Counter_IC_LOADING = 0U;
    rtDW_l.Coulomb_Counter_DSTATE = rtDW_l.Coulomb_Counter;
    addexact(&rtDW_l.Coulomb_Counter_DSTATE, &rtDW_l.Coulomb_Counter_Rem, 0.05F *
             rtb_abs_voltage);         /* HAND EDIT 8 */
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
  rtDW_l.del_v_thr = CUR_REST_DELTA_V;

  /* End of SystemInitialize for SubSystem: '<Root>/asw_batt_soc_current_based_est_100ms' */
}

/*
 * File trailer for generated code.
 *
 * [EOF]
 */

/* IBIS model inputs and BSW interface. */
real32_T rtVxx_bsw_batt_voltage;          /* mean cell voltage less the I x R drop, V */
real32_T rtVxx_bsw_batt_capacity_cycleco; /* Ah                                       */
real32_T rtVxx_bsw_batt_capacity_soc_est; /* Ah                                       */
real32_T rtVxx_bsw_step_scale;            /* step length, 1.0 = 0.1 s                 */
real32_T rtasw_batt_soc_current_based_es; /* always enabled                           */

void CurrentSoc_Restart(bool newSoc)
{
    if (newSoc == true) /* start again from the OCV */
    {
        rtDW_l = (DW_l5){0};
        asw_batt_soc_current_based_est_V001_initialize();
    }

    rtDW_l.Integrator_IC_LOADING      = 1U; /* voltage filter and slope start here  */
    rtM_j->Timing.TaskCounters.TID[1] = 0U;
}

void CurrentSoc_Step(float filteredMean_V, float packCurrent_A, uint16_t resistance_mOhm,
                     uint16_t capacity_mAh, uint32_t intervalTicks, uint32_t gapTicks, SocOutput *out)
{
    static float previousCurrent_A;
    const float capacityAh = (float)capacity_mAh * 0.001F;
    const float drop_V = packCurrent_A * (float)resistance_mOhm * 0.001F;
    const bool bridgeGap = (gapTicks != 0u) && (gapTicks <= CHARGE_GAP_TICKS);
    const uint32_t stepTicks = bridgeGap ? gapTicks : intervalTicks;

    /* Actual Simulink inputs. Positive A means charge. Use the latest A for I*R
     * even when the integrated current spans two samples. */
    rtVxx_bsw_batt_voltage = filteredMean_V - drop_V;
    rtVxx_bsw_batt_current = bridgeGap ? 0.5F * (previousCurrent_A + packCurrent_A) : packCurrent_A;
    previousCurrent_A = packCurrent_A;
    rtVxx_bsw_batt_capacity_cycleco = capacityAh;
    rtVxx_bsw_batt_capacity_soc_est = capacityAh;
    rtVxx_bsw_step_scale            = (float)stepTicks * 0.1F; /* 10 ms ticks to 0.1 s steps */
    rtasw_batt_soc_current_based_es = 1.0F;
#ifdef BMS_MODELS_DEBUG
    out->integratedCurrent_A = rtVxx_bsw_batt_current;
#endif
    asw_batt_soc_current_based_est_V001_step();

    out->socPercent     = rtVnx_asw_soc_percent;
    out->cycleState     = rtDW_l.is_c1_asw_batt_soc_current_base;
    out->cycleCount     = rtVxx_asw_cycle_count;
    out->capacitySum    = rtDW_l.Vxx_asw_capacity_sum;
}

void Soc_Seed(uint8_t socPercent)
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

void Soc_SetCapacitySum(float ah)
{
    rtDW_l.Vxx_asw_capacity_sum = ah;
}

#ifdef BMS_MODELS_DEBUG
void Soc_ReadDebug(BmsModel_Result *result, float filteredMean_V)
{
    result->socInputV = rtVxx_bsw_batt_voltage;
    result->chartSlope = 0.0F;
    result->chartVoltage100uV = (uint16_t)(filteredMean_V * 10000.0F + 0.5F);
    result->estimatorState = rtVnx_asw_soc_est_state;
}
#endif
#endif /* current estimator */
