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
  /* Pooled Parameter (Expression: [0.224041076;0.441135141;1.013474042;1.439767844;2.169203904;2.519035484;3.263357995;4.063178237;4.894991289;5.657595405;6.050845798;6.747079237;7.421347865;8.270994443;8.94120279;9.863017592;10.83994089;11.77344537;12.72865926;13.68387315;14.63908704;15.59430093;16.54951481;17.5047287;18.45994259;19.41515648;20.37037037;21.32558426;22.28079815;23.23601204;24.19122593;25.14643982;26.1016537;27.05686759;28.01208148;28.96729537;29.92250926;30.87772315;31.83293704;32.78815093;33.74336482;34.6985787;35.65379259;36.60900648;37.56422037;38.51943426;39.47464815;40.40091616;41.38507593;42.34028982;43.29550371;44.25071759;45.20593148;46.16114537;47.11635926;48.07157315;49.02678704;49.98200093;50.93721482;51.89242871;52.8476426;53.80285648;54.75807037;55.71328426;56.66849815;57.62371204;58.57892593;59.53413982;60.48935371;61.4445676;62.39978148;63.35499537;64.31020926;65.26542315;66.22063704;67.17585093;68.13106482;69.08627871;70.0414926;70.99670649;71.95192037;72.90713426;73.86234815;74.81756204;75.77277593;76.72798982;77.68320371;78.6384176;79.59363149;80.54884538;81.50405926;82.45927315;83.41448704;84.36970093;85.32491482;86.28012871;87.2353426;88.19055649;89.14577038;90.10098427;91.05619815;92.01141204;92.96662593;93.92183982;94.87705371;95.8322676;96.78748149;97.74269538;98.72685514;99.66277178;100])
   * Referenced by:
   *   '<S1>/ocv_soc'
   *   '<S25>/ocv_soc'
   */
  real32_T pooled4[111];

  /* Pooled Parameter (Expression: [2.815607056;2.850680134;2.892814905;2.940117043;2.958200956;2.997715482;3.032217966;3.071711141;3.106813126;3.135826835;3.162885451;3.180913539;3.208421835;3.229788458;3.255918736;3.282563323;3.304354711;3.326074768;3.343479346;3.357888054;3.370299516;3.3837096;3.393125192;3.403396746;3.412384356;3.422941231;3.433212785;3.443199018;3.453327912;3.463028825;3.472016434;3.480005421;3.488279729;3.495698073;3.503116418;3.510534763;3.517239805;3.523374206;3.529936587;3.535928327;3.541777407;3.548197128;3.554046208;3.559752627;3.566029688;3.571165465;3.577442526;3.58312814;3.589996647;3.596131048;3.602265448;3.608114528;3.615104891;3.621096631;3.629085618;3.636503962;3.644492949;3.652481936;3.661469546;3.670742476;3.679444765;3.688432375;3.697847967;3.707548879;3.71682181;3.726665383;3.736366295;3.745068584;3.754341515;3.764185088;3.773458019;3.783872233;3.792431862;3.80099149;3.809551119;3.817540105;3.826813036;3.835515325;3.843789633;3.85192128;3.860480908;3.869325858;3.878313468;3.887015757;3.896288688;3.906274921;3.916403815;3.926818029;3.937089584;3.947361138;3.957775353;3.968189567;3.979031763;3.988304694;3.996293681;4.004140007;4.010131747;4.017550092;4.024825776;4.030246874;4.036095953;4.041517051;4.04708081;4.053357871;4.059349611;4.066197314;4.075470245;4.087311064;4.105203065;4.116179204;4.2])
   * Referenced by:
   *   '<S1>/ocv_soc'
   *   '<S25>/ocv_soc'
   */
  real32_T pooled5[111];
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
