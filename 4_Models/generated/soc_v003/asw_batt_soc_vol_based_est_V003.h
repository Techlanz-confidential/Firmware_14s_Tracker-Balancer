/*
 * File: asw_batt_soc_vol_based_est_V003.h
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

#ifndef asw_batt_soc_vol_based_est_V003_h_
#define asw_batt_soc_vol_based_est_V003_h_
#ifndef asw_batt_soc_vol_based_est_V003_COMMON_INCLUDES_
#define asw_batt_soc_vol_based_est_V003_COMMON_INCLUDES_
#include "rtwtypes.h"
#endif                    /* asw_batt_soc_vol_based_est_V003_COMMON_INCLUDES_ */

/* Macros for accessing real-time model data structure */
#ifndef rtmGetErrorStatus
#define rtmGetErrorStatus(rtm)         ((rtm)->errorStatus)
#endif

#ifndef rtmSetErrorStatus
#define rtmSetErrorStatus(rtm, val)    ((rtm)->errorStatus = (val))
#endif

#define asw_batt_soc_vol_based_est_V003_M (rtM_j)

/* Forward declaration for rtModel */
typedef struct tag_RTM_j RT_MODEL_d;

/* Block signals and states (default storage) for system '<Root>' */
typedef struct {
  real32_T Probe[2];                   /* '<S8>/Probe' */
  real32_T AvoidDividebyZero;          /* '<S8>/Avoid Divide by Zero' */
  real32_T Saturation;                 /* '<S14>/Saturation' */
  real32_T ocv_soc;                    /* '<S1>/ocv_soc' */
  real32_T Diff;                       /* '<S5>/Diff' */
  real32_T soc;                        /* '<S1>/ocv_based_soc' */
  real32_T Integrator_DSTATE;          /* '<S14>/Integrator' */
  real32_T UD_DSTATE;                  /* '<S7>/UD' */
  real32_T UD_DSTATE_i;                /* '<S5>/UD' */
  real32_T count;                      /* '<S1>/ocv_based_soc' */
  real32_T del_v_thr;                  /* '<S1>/ocv_based_soc' */
  real32_T Ah;                         /* '<S1>/cycle_count' */
  real32_T Vxx_asw_capacity_sum;       /* '<S1>/cycle_count' */
  real32_T slope_fast;                 /* HAND EDIT: 5 s average for the slope */
  real32_T slope_slow;                 /* HAND EDIT: 25 s average for the slope */
  real32_T soc_out;                    /* HAND EDIT: rate-limited SOC, percent */
  uint16_T soc_hold_cont;              /* HAND EDIT: steps left of the SOC hold */
  uint8_T batt_stt_last;               /* HAND EDIT: battery state last step */
  int8_T Integrator_PrevResetState;    /* '<S14>/Integrator' */
  uint8_T UnitDelay_DSTATE;            /* '<S3>/Unit Delay' */
  uint8_T Integrator_IC_LOADING;       /* '<S14>/Integrator' */
  uint8_T is_active_c3_asw_batt_soc_vol_b;/* '<S1>/ocv_based_soc' */
  uint8_T is_c3_asw_batt_soc_vol_based_es;/* '<S1>/ocv_based_soc' */
  uint8_T is_active_c1_asw_batt_soc_vol_b;/* '<S1>/cycle_count' */
  uint8_T is_c1_asw_batt_soc_vol_based_es;/* '<S1>/cycle_count' */
} DW_l5;

/* Real-time Model Data Structure */
struct tag_RTM_j {
  const char_T * volatile errorStatus;

  /*
   * Timing:
   * The following substructure contains information regarding
   * the timing information for the model.
   */
  struct {
    struct {
      uint8_T TID[2];
    } TaskCounters;
  } Timing;
};

/* Block signals and states (default storage) */
extern DW_l5 rtDW_l;

/* Model entry point functions */
extern void asw_batt_soc_vol_based_est_V003_initialize(void);
extern void asw_batt_soc_vol_based_est_V003_step(void);

/* Exported data declaration */

/* Data with Exported storage */
extern uint8_T rtVnx_asw_soc_est_state;/* '<Root>/Vnx_asw_soc_est_state' */
extern uint8_T rtVnx_asw_soc_percent;  /* '<Root>/Vnx_asw_soc_percent' */
extern real32_T rtVxx_asw_load_sag;    /* HAND EDIT: voltage drop of the present load, V */
extern real32_T rtVxx_asw_cycle_count; /* '<Root>/Vxx_asw_cycle_count' */
extern real32_T rtVxx_asw_filtered_voltage;/* '<Root>/Vxx_asw_filtered_voltage' */
extern real32_T rtVxx_asw_filtered_voltage_deri;
                              /* '<Root>/Vxx_asw_filtered_voltage_derivative' */

/* Data with Imported storage */
extern boolean_T rtVbx_asw_chem_lipo;  /* HAND EDIT: 4.2 V cells: the original slope */
extern uint8_T rtVnx_asw_batt_stt;     /* HAND EDIT: battery state chart output */
/* HAND EDIT: 10 min hold of the SOC after a load or a charge, in 0.1 s: a cell recovers that long. */
#define BMS_SOC_HOLD_STEPS (6000U)
extern real32_T rtVxx_bsw_soc_steps;   /* HAND EDIT: length of this step, 1.0 = 0.1 s */
extern real32_T rtVxx_bsw_batt_voltage;/* '<Root>/Vxx_bsw_batt_voltage' */
extern real32_T rtasw_batt_soc_volt_based_est_e;
                               /* '<Root>/asw_batt_soc_volt_based_est_enable' */

/* Real-time Model object */
extern RT_MODEL_d *const rtM_j;

/*-
 * These blocks were eliminated from the model due to optimizations:
 *
 * Block '<S5>/Data Type Duplicate' : Unused code path elimination
 * Block '<S7>/Data Type Duplicate' : Unused code path elimination
 * Block '<S2>/K' : Eliminated nontunable gain of 1
 */

/*-
 * The generated code includes comments that allow you to trace directly
 * back to the appropriate location in the model.  The basic format
 * is <system>/block_name, where system is the system number (uniquely
 * assigned by Simulink) and block_name is the name of the block.
 *
 * Use the MATLAB hilite_system command to trace the generated code back
 * to the model.  For example,
 *
 * hilite_system('<S3>')    - opens system 3
 * hilite_system('<S3>/Kp') - opens and selects block Kp which resides in S3
 *
 * Here is the system hierarchy for this model
 *
 * '<Root>' : 'asw_batt_soc_vol_based_est_V003'
 * '<S1>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms'
 * '<S2>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/Low-Pass Filter (Discrete or Continuous)'
 * '<S3>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/SOC_delSOC'
 * '<S4>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/cycle_count'
 * '<S5>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/filtered_voltage_derivative'
 * '<S6>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/ocv_based_soc'
 * '<S7>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/v_derivative'
 * '<S8>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Enable//disable time constant'
 * '<S9>'   : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Initialization'
 * '<S10>'  : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Integrator (Discrete or Continuous)'
 * '<S11>'  : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Enable//disable time constant/Compare To Constant'
 * '<S12>'  : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Enable//disable time constant/Compare To Zero'
 * '<S13>'  : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Initialization/Init_u'
 * '<S14>'  : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Integrator (Discrete or Continuous)/Discrete'
 * '<S15>'  : 'asw_batt_soc_vol_based_est_V003/asw_batt_soc_volt_based_est_100ms/ocv_based_soc/socfromocv'
 */
#endif                                 /* asw_batt_soc_vol_based_est_V003_h_ */

/*
 * File trailer for generated code.
 *
 * [EOF]
 */
