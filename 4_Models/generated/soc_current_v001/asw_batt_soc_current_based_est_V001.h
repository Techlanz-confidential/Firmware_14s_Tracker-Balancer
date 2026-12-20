/*
 * File: asw_batt_soc_current_based_est_V001.h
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

#ifndef asw_batt_soc_current_based_est_V001_h_
#define asw_batt_soc_current_based_est_V001_h_
#ifndef asw_batt_soc_current_based_est_V001_COMMON_INCLUDES_
#define asw_batt_soc_current_based_est_V001_COMMON_INCLUDES_
#include "rtwtypes.h"
#endif                /* asw_batt_soc_current_based_est_V001_COMMON_INCLUDES_ */

/* Macros for accessing real-time model data structure */
#ifndef rtmGetErrorStatus
#define rtmGetErrorStatus(rtm)         ((rtm)->errorStatus)
#endif

#ifndef rtmSetErrorStatus
#define rtmSetErrorStatus(rtm, val)    ((rtm)->errorStatus = (val))
#endif

#define asw_batt_soc_current_based_est_V001_M (rtM_j)

/* Forward declaration for rtModel */
typedef struct tag_RTM_j RT_MODEL_d;

/* Block signals and states (default storage) for system '<Root>' */
typedef struct {
  real32_T Probe[2];                   /* '<S14>/Probe' */
  real32_T Saturation;                 /* '<S20>/Saturation' */
  real32_T ocv_soc;                    /* '<S1>/ocv_soc' */
  real32_T Coulomb_Counter;            /* '<S1>/Coulomb_Counter' */
  real32_T Integrator;                 /* '<S6>/Integrator' */
  real32_T Diff;                       /* '<S11>/Diff' */
  real32_T soc;                        /* '<S1>/ocv_based_soc' */
  real32_T Integrator_DSTATE;          /* '<S20>/Integrator' */
  real32_T UD_DSTATE;                  /* '<S13>/UD' */
  real32_T Coulomb_Counter_DSTATE;     /* '<S1>/Coulomb_Counter' */
  real32_T Integrator_DSTATE_k;        /* '<S6>/Integrator' */
  real32_T UD_DSTATE_i;                /* '<S11>/UD' */
  real32_T count;                      /* '<S1>/ocv_based_soc' */
  real32_T del_v_thr;                  /* '<S1>/ocv_based_soc' */
  real32_T Vxx_asw_capacity_sum;       /* '<S1>/cycle_count' */
  int8_T Integrator_PrevResetState;    /* '<S20>/Integrator' */
  int8_T Coulomb_Counter_PrevResetState;/* '<S1>/Coulomb_Counter' */
  uint8_T UnitDelay_DSTATE;            /* '<S5>/Unit Delay' */
  uint8_T Integrator_IC_LOADING;       /* '<S20>/Integrator' */
  uint8_T Coulomb_Counter_IC_LOADING;  /* '<S1>/Coulomb_Counter' */
  uint8_T Coulomb_Counter_SYSTEM_ENABLE;/* '<S1>/Coulomb_Counter' */
  uint8_T Integrator_SYSTEM_ENABLE;    /* '<S6>/Integrator' */
  uint8_T is_active_c3_asw_batt_soc_curre;/* '<S1>/ocv_based_soc' */
  uint8_T is_c3_asw_batt_soc_current_base;/* '<S1>/ocv_based_soc' */
  uint8_T is_active_c1_asw_batt_soc_curre;/* '<S1>/cycle_count' */
  uint8_T is_c1_asw_batt_soc_current_base;/* '<S1>/cycle_count' */
  boolean_T asw_batt_soc_current_based_est_;
                             /* '<Root>/asw_batt_soc_current_based_est_100ms' */
} DW_l5;

/* Constant parameters (default storage) */
typedef struct {
  /* 21-point SOC (%) and OCV (V) breakpoints */
  real32_T pooled4[21];
  real32_T pooled5[21];
} ConstP_df;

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

/* Constant parameters (default storage) */
extern const ConstP_df rtConstP;

/* Model entry point functions */
extern void asw_batt_soc_current_based_est_V001_initialize(void);
extern void asw_batt_soc_current_based_est_V001_step(void);

/* Exported data declaration */

/* Data with Exported storage */
extern uint8_T rtVnx_asw_soc_est_state;/* '<Root>/Vnx_asw_soc_est_state' */
extern uint8_T rtVnx_asw_soc_percent;  /* '<Root>/Vnx_asw_soc_percent' */
extern real32_T rtVxx_asw_cycle_count; /* '<Root>/Vxx_asw_cycle_count' */
extern real32_T rtVxx_asw_filtered_voltage;/* '<Root>/Vxx_asw_filtered_voltage' */
extern real32_T rtVxx_asw_filtered_voltage_deri;
                              /* '<Root>/Vxx_asw_filtered_voltage_derivative' */

/* Data with Imported storage */
extern uint8_T rtVnx_asw_batt_stt;     /* '<Root>/Vnx_asw_batt_stt' */
extern real32_T rtVxx_bsw_batt_capacity_cycleco;
                                 /* '<Root>/Vxx_bsw_batt_capacity_cyclecount' */
extern real32_T rtVxx_bsw_batt_capacity_soc_est;
                                    /* '<Root>/Vxx_bsw_batt_capacity_soc_est' */
extern real32_T rtVxx_bsw_batt_current;/* '<Root>/Vxx_bsw_batt_current' */
extern real32_T rtVxx_bsw_batt_voltage;/* '<Root>/Vxx_bsw_batt_voltage' */
extern real32_T rtasw_batt_soc_current_based_es;
                            /* '<Root>/asw_batt_soc_current_based_est_enable' */

/* Real-time Model object */
extern RT_MODEL_d *const rtM_j;

/*-
 * These blocks were eliminated from the model due to optimizations:
 *
 * Block '<S11>/Data Type Duplicate' : Unused code path elimination
 * Block '<S13>/Data Type Duplicate' : Unused code path elimination
 * Block '<S4>/K' : Eliminated nontunable gain of 1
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
 * '<Root>' : 'asw_batt_soc_current_based_est_V001'
 * '<S1>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms'
 * '<S2>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Compare To Constant'
 * '<S3>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Compare To Constant1'
 * '<S4>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Low-Pass Filter (Discrete or Continuous)'
 * '<S5>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/SOC_delSOC'
 * '<S6>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Slope_Matching'
 * '<S7>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/check_Standby'
 * '<S8>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/check_charge'
 * '<S9>'   : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/check_discharge'
 * '<S10>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/cycle_count'
 * '<S11>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/filtered_voltage_derivative'
 * '<S12>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/ocv_based_soc'
 * '<S13>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/v_derivative'
 * '<S14>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Enable//disable time constant'
 * '<S15>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Initialization'
 * '<S16>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Integrator (Discrete or Continuous)'
 * '<S17>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Enable//disable time constant/Compare To Constant'
 * '<S18>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Enable//disable time constant/Compare To Zero'
 * '<S19>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Initialization/Init_u'
 * '<S20>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Low-Pass Filter (Discrete or Continuous)/Integrator (Discrete or Continuous)/Discrete'
 * '<S21>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Slope_Matching/Subsystem'
 * '<S22>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Slope_Matching/Subsystem/Compare To Constant2'
 * '<S23>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Slope_Matching/Subsystem/Compare To Constant3'
 * '<S24>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/Slope_Matching/Subsystem/Compare To Constant4'
 * '<S25>'  : 'asw_batt_soc_current_based_est_V001/asw_batt_soc_current_based_est_100ms/ocv_based_soc/socfromocv'
 */
#endif                              /* asw_batt_soc_current_based_est_V001_h_ */

/*
 * File trailer for generated code.
 *
 * [EOF]
 */
