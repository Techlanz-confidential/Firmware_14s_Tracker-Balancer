/*
 * File: asw_batt_stt_machine_V002.h
 *
 * Code generated for Simulink model 'asw_batt_stt_machine_V002'.
 *
 * Model version                  : 9.178
 * Simulink Coder version         : 24.1 (R2024a) 19-Nov-2023
 * C/C++ source code generated on : Thu May  7 00:56:57 2026
 *
 * Target selection: ert.tlc
 * Embedded hardware selection: ARM Compatible->ARM Cortex-M
 * Code generation objectives:
 *    1. Execution efficiency
 *    2. RAM efficiency
 * Validation result: Not run
 */

#ifndef asw_batt_stt_machine_V002_h_
#define asw_batt_stt_machine_V002_h_
#ifndef asw_batt_stt_machine_V002_COMMON_INCLUDES_
#define asw_batt_stt_machine_V002_COMMON_INCLUDES_
#include "rtwtypes.h"
#endif                          /* asw_batt_stt_machine_V002_COMMON_INCLUDES_ */

/* Macros for accessing real-time model data structure */
#ifndef rtmGetErrorStatus
#define rtmGetErrorStatus(rtm)         ((rtm)->errorStatus)
#endif

#ifndef rtmSetErrorStatus
#define rtmSetErrorStatus(rtm, val)    ((rtm)->errorStatus = (val))
#endif

#define asw_batt_stt_machine_V002_M    (chartModel)

/* Forward declaration for rtModel */
typedef struct ChartModelTag ChartModel;

/* Block signals and states (default storage) for system '<Root>' */
typedef struct {
  real32_T Vxx_asw_ref_volt;           /* HAND EDIT: Charge peak / Discharge local peak */
  real32_T Vxx_asw_chg_avg_volt;       /* HAND EDIT: 20 s average in Charge */
  real32_T Vxx_asw_chg_mark_volt;      /* HAND EDIT: that average at the window start */
  real32_T Vxx_asw_chg_tail_volt;      /* HAND EDIT: that average 60 s before the window ends */
  real32_T Vxx_asw_settle_slope;       /* HAND EDIT: slowest fall since Charge ended */
  real32_T Vxx_asw_rebound_slope;      /* HAND EDIT: slowest rise since Discharge ended */
  real32_T Vxx_asw_dsg_low_volt;       /* HAND EDIT: lowest confirmed voltage in Discharge */
  real32_T Vxx_asw_dsg_low_sag;        /* HAND EDIT: drop of the load at that voltage */
  int16_T Vnx_asw_discharge_det_cont;  /* '<S1>/asw_batt_stt_machine' */
  int16_T Vnx_asw_quiet_cont;          /* HAND EDIT: steps the voltage was flat in Standby */
  int16_T Vnx__asw_chg_det_cont;       /* '<S1>/asw_batt_stt_machine' */
  uint16_T Vnx_asw_chg_ext_cont;       /* '<S1>/asw_batt_stt_machine' */
  uint16_T Vnx_asw_chg_fall_cont;      /* HAND EDIT: steps below the Charge peak */
  uint16_T Vnx_asw_discharge_ext_cont; /* '<S1>/asw_batt_stt_machine' */
  uint16_T Vnx_asw_config_confirm_tmr; /* '<S1>/asw_batt_stt_machine' */
  uint16_T Vnx_asw_standby_tmr;        /* '<S1>/asw_batt_stt_machine' */
  uint8_T Vnx_asw_sleep_timer_ticks;   /* '<S1>/asw_batt_stt_machine' */
  uint8_T Vnx_asw_storage_target_ticks;/* '<S1>/asw_batt_stt_machine' */
  uint8_T Vnx_asw_soc_sleep_ext;       /* '<S1>/asw_batt_stt_machine' */
  uint8_T is_active_c3_asw_batt_stt_machi;/* '<S1>/asw_batt_stt_machine' */
  uint8_T is_c3_asw_batt_stt_machine_V002;/* '<S1>/asw_batt_stt_machine' */
  uint8_T is_SLEEP;                    /* '<S1>/asw_batt_stt_machine' */
  boolean_T Vbx_asw_config_pending_flag;/* '<S1>/asw_batt_stt_machine' */
} ChartState;

/* Real-time Model Data Structure */
struct ChartModelTag {
  const char_T * volatile errorStatus;
};

/* Block signals and states (default storage) */
extern ChartState chartState;

/* Model entry point functions */
extern void asw_batt_stt_machine_V002_initialize(void);
extern void asw_batt_stt_machine_V002_step(void);

/* Exported data declaration */

/* Data with Exported storage */
extern boolean_T rtVbx_asw_act_bal_stt;/* '<Root>/Vbx_asw_act_bal_stt' */
extern boolean_T rtVbx_asw_buck_en;    /* '<Root>/Vbx_asw_buck_en' */
extern boolean_T rtVbx_asw_buzzer_en;  /* '<Root>/Vbx_asw_buzzer_en' */
extern boolean_T rtVbx_asw_config_accept_flag;/* '<Root>/Vbx_asw_config_accept_flag' */
extern boolean_T rtVbx_asw_enable;     /* '<Root>/Vbx_asw_enable' */
extern boolean_T rtVbx_asw_fault_en;   /* '<Root>/Vbx_asw_fault_en' */
extern boolean_T rtVbx_asw_pas_bal_stt;/* '<Root>/Vbx_asw_pas_bal_stt' */
extern uint8_T rtVnx_asw_batt_stt;     /* '<Root>/Vnx_asw_batt_stt' */
extern uint8_T rtVnx_asw_mode;         /* '<Root>/Vnx_asw_mode' */

/* Data with Imported storage */
/* HAND EDIT: V002 may define an input as a constant of the build (then there is no variable). */
#ifndef rtVxx_asw_load_sag
extern real32_T rtVxx_asw_load_sag;    /* HAND EDIT: voltage drop of the present load, V */
#endif
#ifndef rtVbx_asw_chem_lipo
extern boolean_T rtVbx_asw_chem_lipo;  /* HAND EDIT: 4.2 V cells: the original conditions */
#endif
#ifndef rtVbx_asw_current_based
extern boolean_T rtVbx_asw_current_based;/* HAND EDIT: true = use the current     */
#endif
extern real32_T rtVxx_bsw_batt_current;/* HAND EDIT: '<Root>/Vxx_bsw_batt_current' */
extern boolean_T rtVbx_asw_ble_conn;   /* '<Root>/Vbx_asw_ble_conn' */
extern boolean_T rtVbx_bsw_act_bal_en; /* '<Root>/Vbx_bsw_act_bal_en' */
extern boolean_T rtVbx_bsw_app_config_request;/* '<Root>/Vbx_bsw_app_config_request' */
extern boolean_T rtVbx_bsw_ota_update; /* '<Root>/Vbx_bsw_ota_update' */
extern boolean_T rtVbx_bsw_pas_bal_en; /* '<Root>/Vbx_bsw_pas_bal_en' */
extern boolean_T rtVbx_bsw_shipping_mode_input;
                                      /* '<Root>/Vbx_bsw_shipping_mode_input' */
extern uint8_T rtVnx_asw_soc_percent;  /* '<Root>/Vnx_asw_soc_percent' */
extern uint16_T rtVnx_bsw_button_time; /* '<Root>/Vnx_bsw_button_time' */
extern uint8_T rtVnx_bsw_storage_time_input;/* '<Root>/Vnx_bsw_storage_time_input' */
#ifndef rtVxx_asw_filtered_voltage     /* HAND EDIT */
extern real32_T rtVxx_asw_filtered_voltage;/* '<Root>/Vxx_asw_filtered_voltage' */
extern real32_T rtVxx_asw_filtered_voltage_deri;
                              /* '<Root>/Vxx_asw_filtered_voltage_derivative' */
#endif
extern real32_T rtVxx_bsw_max_cell_volt;/* '<Root>/Vxx_bsw_max_cell_volt' */
extern real32_T rtVxx_bsw_min_cell_volt;/* '<Root>/Vxx_bsw_min_cell_volt' */
extern real32_T rtVxx_bsw_storage_mode_volt;/* '<Root>/Vxx_bsw_storage_mode_volt' */
extern boolean_T rtasw_batt_stt_machine_enable;
                                      /* '<Root>/asw_batt_stt_machine_enable' */

/* Real-time Model object */
extern ChartModel *const chartModel;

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
 * '<Root>' : 'asw_batt_stt_machine_V002'
 * '<S1>'   : 'asw_batt_stt_machine_V002/asw_batt_stt_machine_100ms'
 * '<S2>'   : 'asw_batt_stt_machine_V002/asw_batt_stt_machine_100ms/asw_batt_stt_machine'
 */
#endif                                 /* asw_batt_stt_machine_V002_h_ */

/*
 * File trailer for generated code.
 *
 * [EOF]
 */
