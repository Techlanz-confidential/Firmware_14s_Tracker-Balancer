/*
 * File: asw_batt_stt_machine_V002.c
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

#include "asw_batt_stt_machine_V002.h"
#include "rtwtypes.h"
#include <math.h>

/* Named constants for Chart: '<S1>/asw_batt_stt_machine' */
#define IN_CHARGE                      ((uint8_T)1U)
#define IN_CONFIG_CONFIRMATION         ((uint8_T)2U)
#define IN_DISCHARGE                   ((uint8_T)3U)
#define IN_NORMAL_SLEEP                ((uint8_T)1U)
#define IN_NO_ACTIVE_CHILD             ((uint8_T)0U)
#define IN_OTA_UPDATE                  ((uint8_T)4U)
#define IN_SHIPPING_MODE               ((uint8_T)5U)
#define IN_SLEEP                       ((uint8_T)6U)
#define IN_STANDBY                     ((uint8_T)7U)
#define IN_STORAGE                     ((uint8_T)2U)
#define Nnx_asw_tmr_120s               ((uint16_T)1200U)
#define Nnx_asw_tmr_60s                ((uint16_T)600U)

/* Exported data definition */

/* Data with Exported storage */
boolean_T rtVbx_asw_act_bal_stt;       /* '<Root>/Vbx_asw_act_bal_stt' */
boolean_T rtVbx_asw_buck_en;           /* '<Root>/Vbx_asw_buck_en' */
boolean_T rtVbx_asw_buzzer_en;         /* '<Root>/Vbx_asw_buzzer_en' */
boolean_T rtVbx_asw_config_accept_flag;/* '<Root>/Vbx_asw_config_accept_flag' */
boolean_T rtVbx_asw_enable;            /* '<Root>/Vbx_asw_enable' */
boolean_T rtVbx_asw_fault_en;          /* '<Root>/Vbx_asw_fault_en' */
boolean_T rtVbx_asw_pas_bal_stt;       /* '<Root>/Vbx_asw_pas_bal_stt' */
uint8_T rtVnx_asw_batt_stt;            /* '<Root>/Vnx_asw_batt_stt' */
uint8_T rtVnx_asw_mode;                /* '<Root>/Vnx_asw_mode' */

/* Block signals and states (default storage) */
DW_l5 rtDW_l;

/* Real-time model */
static RT_MODEL_d rtM_j_;
RT_MODEL_d *const rtM_j = &rtM_j_;

/* Forward declaration for local functions */
static void STANDBY(void);

/* Function for Chart: '<S1>/asw_batt_stt_machine' */
static void STANDBY(void)
{
  int32_T qY_0;
  uint32_T qY;
  boolean_T guard1;
  boolean_T guard2;

  /* Inport: '<Root>/Vbx_asw_ble_conn' incorporates:
   *  Inport: '<Root>/Vbx_bsw_act_bal_en'
   *  Inport: '<Root>/Vbx_bsw_pas_bal_en'
   */
  if ((rtDW_l.Vnx_asw_standby_tmr == 0) && (!rtVbx_asw_ble_conn) &&
      (!rtVbx_bsw_act_bal_en) && (!rtVbx_bsw_pas_bal_en)) {
    rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_SLEEP;

    /* Outport: '<Root>/Vbx_asw_enable' */
    rtVbx_asw_enable = false;

    /* Outport: '<Root>/Vnx_asw_mode' */
    rtVnx_asw_mode = 2U;

    /* Outport: '<Root>/Vbx_asw_buck_en' */
    rtVbx_asw_buck_en = false;

    /* Outport: '<Root>/Vbx_asw_fault_en' */
    rtVbx_asw_fault_en = true;

    /* Outport: '<Root>/Vbx_asw_buzzer_en' */
    rtVbx_asw_buzzer_en = true;

    /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
    rtVbx_asw_act_bal_stt = false;

    /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
    rtVbx_asw_pas_bal_stt = false;

    /* Inport: '<Root>/Vnx_bsw_storage_time_input' */
    qY_0 = rtVnx_bsw_storage_time_input * 36000;
    if (qY_0 < 256) {
      rtDW_l.Vnx_asw_storage_target_ticks = (uint8_T)qY_0;
    } else {
      rtDW_l.Vnx_asw_storage_target_ticks = MAX_uint8_T;
    }

    /* Inport: '<Root>/Vnx_asw_soc_percent' */
    /* MW:begin MISRA2012:D4.1 CERT-C:INT30-C 'Justifying MISRA CPP rule violation' */
    qY = (uint32_T)rtVnx_asw_soc_percent - /*MW:OvSatOk*/
      rtDW_l.Vnx_asw_soc_sleep_ext;

    /* MW:end MISRA2012:D4.1 CERT-C:INT30-C */
    if (qY > rtVnx_asw_soc_percent) {
      qY = 0U;
    }

    /* End of Inport: '<Root>/Vnx_asw_soc_percent' */
    if ((int32_T)qY > 2) {
      rtDW_l.Vnx_asw_sleep_timer_ticks = 0U;
    }

    rtDW_l.is_SLEEP = IN_NORMAL_SLEEP;

    /* Outport: '<Root>/Vnx_asw_batt_stt' */
    rtVnx_asw_batt_stt = 11U;
  } else {
    guard1 = false;
    guard2 = false;
    if (rtDW_l.Vnx_asw_discharge_det_cont >= 30) {
      rtDW_l.Vnx_asw_discharge_det_cont = 0;
      guard1 = true;
    } else if (rtDW_l.Vnx__asw_chg_det_cont >= 30) {
      rtDW_l.Vnx__asw_chg_det_cont = 0;
      guard2 = true;
    } else if (rtDW_l.Vbx_asw_config_pending_flag && rtVbx_asw_ble_conn &&
               (rtVnx_bsw_button_time >= 3)) {
      rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_CONFIG_CONFIRMATION;

      /* Outport: '<Root>/Vnx_asw_batt_stt' */
      rtVnx_asw_batt_stt = 5U;

      /* Outport: '<Root>/Vnx_asw_mode' */
      rtVnx_asw_mode = 4U;

      /* Outport: '<Root>/Vbx_asw_buck_en' */
      rtVbx_asw_buck_en = true;

      /* Outport: '<Root>/Vbx_asw_fault_en' */
      rtVbx_asw_fault_en = true;

      /* Outport: '<Root>/Vbx_asw_buzzer_en' */
      rtVbx_asw_buzzer_en = true;

      /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
      rtVbx_asw_act_bal_stt = true;

      /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
      rtVbx_asw_pas_bal_stt = true;
      rtDW_l.Vnx_asw_config_confirm_tmr = 0U;

      /* Outport: '<Root>/Vbx_asw_config_accept_flag' */
      rtVbx_asw_config_accept_flag = true;
    } else if (rtVbx_asw_ble_conn && rtVbx_bsw_ota_update) {
      rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_OTA_UPDATE;

      /* Outport: '<Root>/Vnx_asw_batt_stt' */
      rtVnx_asw_batt_stt = 6U;

      /* Outport: '<Root>/Vbx_asw_enable' */
      rtVbx_asw_enable = true;

      /* Outport: '<Root>/Vnx_asw_mode' */
      rtVnx_asw_mode = 5U;

      /* Outport: '<Root>/Vbx_asw_buck_en' */
      rtVbx_asw_buck_en = true;

      /* Outport: '<Root>/Vbx_asw_fault_en' */
      rtVbx_asw_fault_en = true;

      /* Outport: '<Root>/Vbx_asw_buzzer_en' */
      rtVbx_asw_buzzer_en = true;

      /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
      rtVbx_asw_act_bal_stt = false;

      /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
      rtVbx_asw_pas_bal_stt = false;
    } else if ((rtVxx_asw_filtered_voltage_deri > 0.01) &&
               (rtDW_l.Vnx__asw_chg_det_cont > 0)) {
      guard2 = true;
    } else if ((rtVxx_asw_filtered_voltage_deri < -0.01) &&
               (rtDW_l.Vnx_asw_discharge_det_cont > 0)) {
      guard1 = true;
    } else {
      if (rtDW_l.Vnx_asw_standby_tmr > 0) {
        qY_0 = (int32_T)(rtDW_l.Vnx_asw_standby_tmr - /*MW:OvSatOk*/ 1U);
        if (rtDW_l.Vnx_asw_standby_tmr - 1U > rtDW_l.Vnx_asw_standby_tmr) {
          qY_0 = 0;
        }

        rtDW_l.Vnx_asw_standby_tmr = (uint16_T)qY_0;
      }

      /* Inport: '<Root>/Vnx_bsw_button_time' */
      if (rtVnx_bsw_button_time > 0) {
        rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_120s;

        /* Outport: '<Root>/Vbx_asw_enable' */
        rtVbx_asw_enable = true;

        /* Outport: '<Root>/Vbx_asw_buck_en' */
        rtVbx_asw_buck_en = true;
      }

      /* End of Inport: '<Root>/Vnx_bsw_button_time' */

      /* Outport: '<Root>/Vbx_asw_enable' */
      rtVbx_asw_enable = ((rtDW_l.Vnx_asw_standby_tmr != Nnx_asw_tmr_60s) &&
                          rtVbx_asw_enable);

      /* Outport: '<Root>/Vbx_asw_buck_en' */
      rtVbx_asw_buck_en = (((rtDW_l.Vnx_asw_standby_tmr != 0) ||
                            rtVbx_asw_ble_conn) && rtVbx_asw_buck_en);
      if (rtDW_l.Vnx__asw_chg_det_cont < 0) {
        rtDW_l.Vnx__asw_chg_det_cont++;
      }

      if (rtDW_l.Vnx_asw_discharge_det_cont < 0) {
        rtDW_l.Vnx_asw_discharge_det_cont++;
      }

      /* Inport: '<Root>/Vxx_asw_filtered_voltage_derivative' */
      if ((rtVxx_asw_filtered_voltage_deri > 0.0005) &&
          (rtDW_l.Vnx__asw_chg_det_cont >= 0)) {
        rtDW_l.Vnx__asw_chg_det_cont++;
      } else if ((rtVxx_asw_filtered_voltage_deri < 0.0005) &&
                 (rtDW_l.Vnx__asw_chg_det_cont >= 0)) {
        rtDW_l.Vnx__asw_chg_det_cont = 0;
      }

      if ((rtVxx_asw_filtered_voltage_deri < -0.0005) &&
          (rtDW_l.Vnx_asw_discharge_det_cont >= 0)) {
        rtDW_l.Vnx_asw_discharge_det_cont++;
      } else if ((rtVxx_asw_filtered_voltage_deri > -0.0005) &&
                 (rtDW_l.Vnx_asw_discharge_det_cont >= 0)) {
        rtDW_l.Vnx_asw_discharge_det_cont = 0;
      }

      /* End of Inport: '<Root>/Vxx_asw_filtered_voltage_derivative' */

      /* Inport: '<Root>/Vbx_bsw_app_config_request' */
      rtDW_l.Vbx_asw_config_pending_flag = (rtVbx_bsw_app_config_request ||
        rtDW_l.Vbx_asw_config_pending_flag);
      rtDW_l.Vbx_asw_config_pending_flag =
        (((!rtDW_l.Vbx_asw_config_pending_flag) || rtVbx_asw_ble_conn) &&
         rtDW_l.Vbx_asw_config_pending_flag);
    }

    if (guard2) {
      rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_CHARGE;

      /* Outport: '<Root>/Vnx_asw_batt_stt' */
      rtVnx_asw_batt_stt = 3U;

      /* Outport: '<Root>/Vbx_asw_enable' */
      rtVbx_asw_enable = true;

      /* Outport: '<Root>/Vnx_asw_mode' */
      rtVnx_asw_mode = 1U;

      /* Outport: '<Root>/Vbx_asw_buck_en' */
      rtVbx_asw_buck_en = true;

      /* Outport: '<Root>/Vbx_asw_fault_en' */
      rtVbx_asw_fault_en = true;

      /* Outport: '<Root>/Vbx_asw_buzzer_en' */
      rtVbx_asw_buzzer_en = true;

      /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
      rtVbx_asw_act_bal_stt = true;

      /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
      rtVbx_asw_pas_bal_stt = true;
    }

    if (guard1) {
      rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_DISCHARGE;

      /* Outport: '<Root>/Vnx_asw_batt_stt' */
      rtVnx_asw_batt_stt = 2U;

      /* Outport: '<Root>/Vbx_asw_enable' */
      rtVbx_asw_enable = true;

      /* Outport: '<Root>/Vnx_asw_mode' */
      rtVnx_asw_mode = 2U;

      /* Outport: '<Root>/Vbx_asw_buck_en' */
      rtVbx_asw_buck_en = true;

      /* Outport: '<Root>/Vbx_asw_fault_en' */
      rtVbx_asw_fault_en = true;

      /* Outport: '<Root>/Vbx_asw_buzzer_en' */
      rtVbx_asw_buzzer_en = true;

      /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
      rtVbx_asw_act_bal_stt = true;

      /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
      rtVbx_asw_pas_bal_stt = false;
    }
  }

  /* End of Inport: '<Root>/Vbx_asw_ble_conn' */
}

/* Model step function */
void asw_batt_stt_machine_V002_step(void)
{
  uint32_T tmp;

  /* Outputs for Enabled SubSystem: '<Root>/asw_batt_stt_machine_100ms' incorporates:
   *  EnablePort: '<S1>/asw_batt_stt_machine_enable'
   */
  /* Inport: '<Root>/asw_batt_stt_machine_enable' */
  if (rtasw_batt_stt_machine_enable) {
    /* Chart: '<S1>/asw_batt_stt_machine' incorporates:
     *  Inport: '<Root>/Vbx_asw_ble_conn'
     *  Inport: '<Root>/Vbx_bsw_ota_update'
     *  Inport: '<Root>/Vnx_asw_soc_percent'
     *  Inport: '<Root>/Vnx_bsw_button_time'
     *  Inport: '<Root>/Vxx_asw_filtered_voltage'
     *  Inport: '<Root>/Vxx_asw_filtered_voltage_derivative'
     *  Inport: '<Root>/Vxx_bsw_max_cell_volt'
     *  Inport: '<Root>/Vxx_bsw_min_cell_volt'
     *  Inport: '<Root>/Vxx_bsw_storage_mode_volt'
     */
    if (rtDW_l.is_active_c3_asw_batt_stt_machi == 0U) {
      rtDW_l.is_active_c3_asw_batt_stt_machi = 1U;
      rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

      /* Outport: '<Root>/Vnx_asw_batt_stt' */
      rtVnx_asw_batt_stt = 0U;
      rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_120s;

      /* Outport: '<Root>/Vbx_asw_enable' */
      rtVbx_asw_enable = true;

      /* Outport: '<Root>/Vnx_asw_mode' */
      rtVnx_asw_mode = 2U;

      /* Outport: '<Root>/Vbx_asw_buck_en' */
      rtVbx_asw_buck_en = true;

      /* Outport: '<Root>/Vbx_asw_fault_en' */
      rtVbx_asw_fault_en = true;

      /* Outport: '<Root>/Vbx_asw_buzzer_en' */
      rtVbx_asw_buzzer_en = true;

      /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
      rtVbx_asw_act_bal_stt = true;

      /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
      rtVbx_asw_pas_bal_stt = true;
    } else {
      switch (rtDW_l.is_c3_asw_batt_stt_machine_V002) {
       case IN_CHARGE:
        if (((rtDW_l.Vnx_asw_chg_ext_cont >= 100) && (rtVxx_asw_filtered_voltage
              <= 4.15)) || ((rtDW_l.Vnx_asw_chg_ext_cont >= 250) &&
                            (rtVxx_asw_filtered_voltage > 4.15)) ||
            (rtVxx_asw_filtered_voltage_deri < -0.0005)) {
          rtDW_l.Vnx_asw_chg_ext_cont = 0U;
          rtDW_l.Vnx_asw_discharge_det_cont = -200;
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_120s;

          /* Outport: '<Root>/Vbx_asw_enable' */
          rtVbx_asw_enable = true;

          /* Outport: '<Root>/Vnx_asw_mode' */
          rtVnx_asw_mode = 2U;

          /* Outport: '<Root>/Vbx_asw_buck_en' */
          rtVbx_asw_buck_en = true;

          /* Outport: '<Root>/Vbx_asw_fault_en' */
          rtVbx_asw_fault_en = true;

          /* Outport: '<Root>/Vbx_asw_buzzer_en' */
          rtVbx_asw_buzzer_en = true;

          /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
          rtVbx_asw_act_bal_stt = true;

          /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
          rtVbx_asw_pas_bal_stt = true;
        } else if ((rtVxx_asw_filtered_voltage_deri < 0.0001) &&
                   (rtVxx_asw_filtered_voltage <= 4.15)) {
          tmp = rtDW_l.Vnx_asw_chg_ext_cont + 1U;
          if (rtDW_l.Vnx_asw_chg_ext_cont + 1U > 65535U) {
            tmp = 65535U;
          }

          rtDW_l.Vnx_asw_chg_ext_cont = (uint16_T)tmp;
        } else if ((rtVxx_asw_filtered_voltage_deri < 1.0E-5) &&
                   (rtVxx_asw_filtered_voltage > 4.15)) {
          tmp = rtDW_l.Vnx_asw_chg_ext_cont + 1U;
          if (rtDW_l.Vnx_asw_chg_ext_cont + 1U > 65535U) {
            tmp = 65535U;
          }

          rtDW_l.Vnx_asw_chg_ext_cont = (uint16_T)tmp;
        } else {
          rtDW_l.Vnx_asw_chg_ext_cont = 0U;
        }
        break;

       case IN_CONFIG_CONFIRMATION:
        if (rtDW_l.Vnx_asw_config_confirm_tmr >= 30) {
          /* Outport: '<Root>/Vbx_asw_config_accept_flag' */
          rtVbx_asw_config_accept_flag = false;
          rtDW_l.Vbx_asw_config_pending_flag = false;
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_120s;

          /* Outport: '<Root>/Vbx_asw_enable' */
          rtVbx_asw_enable = true;

          /* Outport: '<Root>/Vnx_asw_mode' */
          rtVnx_asw_mode = 2U;

          /* Outport: '<Root>/Vbx_asw_buck_en' */
          rtVbx_asw_buck_en = true;

          /* Outport: '<Root>/Vbx_asw_fault_en' */
          rtVbx_asw_fault_en = true;

          /* Outport: '<Root>/Vbx_asw_buzzer_en' */
          rtVbx_asw_buzzer_en = true;

          /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
          rtVbx_asw_act_bal_stt = true;

          /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
          rtVbx_asw_pas_bal_stt = true;
        } else {
          rtDW_l.Vnx_asw_config_confirm_tmr++;

          /* Outport: '<Root>/Vbx_asw_enable' */
          rtVbx_asw_enable = (rtDW_l.Vnx_asw_config_confirm_tmr < 30);
        }
        break;

       case IN_DISCHARGE:
        if ((rtDW_l.Vnx_asw_discharge_ext_cont >= 100) ||
            (rtVxx_asw_filtered_voltage_deri > 0.0005)) {
          rtDW_l.Vnx_asw_discharge_ext_cont = 0U;
          rtDW_l.Vnx__asw_chg_det_cont = -200;
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_120s;

          /* Outport: '<Root>/Vbx_asw_enable' */
          rtVbx_asw_enable = true;

          /* Outport: '<Root>/Vnx_asw_mode' */
          rtVnx_asw_mode = 2U;

          /* Outport: '<Root>/Vbx_asw_buck_en' */
          rtVbx_asw_buck_en = true;

          /* Outport: '<Root>/Vbx_asw_fault_en' */
          rtVbx_asw_fault_en = true;

          /* Outport: '<Root>/Vbx_asw_buzzer_en' */
          rtVbx_asw_buzzer_en = true;

          /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
          rtVbx_asw_act_bal_stt = true;

          /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
          rtVbx_asw_pas_bal_stt = true;
        } else if (rtVxx_asw_filtered_voltage_deri > -0.0001) {
          rtDW_l.Vnx_asw_discharge_ext_cont++;
        } else {
          rtDW_l.Vnx_asw_discharge_ext_cont = 0U;
        }
        break;

       case IN_OTA_UPDATE:
        if (!rtVbx_bsw_ota_update) {
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_120s;

          /* Outport: '<Root>/Vbx_asw_enable' */
          rtVbx_asw_enable = true;

          /* Outport: '<Root>/Vnx_asw_mode' */
          rtVnx_asw_mode = 2U;

          /* Outport: '<Root>/Vbx_asw_buck_en' */
          rtVbx_asw_buck_en = true;

          /* Outport: '<Root>/Vbx_asw_fault_en' */
          rtVbx_asw_fault_en = true;

          /* Outport: '<Root>/Vbx_asw_buzzer_en' */
          rtVbx_asw_buzzer_en = true;

          /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
          rtVbx_asw_act_bal_stt = true;

          /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
          rtVbx_asw_pas_bal_stt = true;
        }
        break;

       case IN_SHIPPING_MODE:
        if (rtVnx_bsw_button_time > 10) {
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_120s;

          /* Outport: '<Root>/Vbx_asw_enable' */
          rtVbx_asw_enable = true;

          /* Outport: '<Root>/Vnx_asw_mode' */
          rtVnx_asw_mode = 2U;

          /* Outport: '<Root>/Vbx_asw_buck_en' */
          rtVbx_asw_buck_en = true;

          /* Outport: '<Root>/Vbx_asw_fault_en' */
          rtVbx_asw_fault_en = true;

          /* Outport: '<Root>/Vbx_asw_buzzer_en' */
          rtVbx_asw_buzzer_en = true;

          /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
          rtVbx_asw_act_bal_stt = true;

          /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
          rtVbx_asw_pas_bal_stt = true;
        }
        break;

       case IN_SLEEP:
        if ((rtVnx_bsw_button_time > 0) || rtVbx_asw_ble_conn || (fabsf
             (rtVxx_asw_filtered_voltage_deri) > 0.0005)) {
          rtDW_l.Vnx_asw_soc_sleep_ext = rtVnx_asw_soc_percent;
          rtDW_l.is_SLEEP = IN_NO_ACTIVE_CHILD;
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' incorporates:
           *  Inport: '<Root>/Vnx_asw_soc_percent'
           */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_120s;

          /* Outport: '<Root>/Vbx_asw_enable' */
          rtVbx_asw_enable = true;

          /* Outport: '<Root>/Vnx_asw_mode' */
          rtVnx_asw_mode = 2U;

          /* Outport: '<Root>/Vbx_asw_buck_en' */
          rtVbx_asw_buck_en = true;

          /* Outport: '<Root>/Vbx_asw_fault_en' */
          rtVbx_asw_fault_en = true;

          /* Outport: '<Root>/Vbx_asw_buzzer_en' */
          rtVbx_asw_buzzer_en = true;

          /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
          rtVbx_asw_act_bal_stt = true;

          /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
          rtVbx_asw_pas_bal_stt = true;
        } else {
          if (rtDW_l.Vnx_asw_sleep_timer_ticks <
              rtDW_l.Vnx_asw_storage_target_ticks) {
            rtDW_l.Vnx_asw_sleep_timer_ticks++;
          }

          if (rtDW_l.is_SLEEP == IN_NORMAL_SLEEP) {
            if ((rtDW_l.Vnx_asw_sleep_timer_ticks >=
                 rtDW_l.Vnx_asw_storage_target_ticks) &&
                (rtDW_l.Vnx_asw_storage_target_ticks > 0) &&
                (rtVxx_bsw_min_cell_volt > rtVxx_bsw_storage_mode_volt + 0.5F))
            {
              rtDW_l.is_SLEEP = IN_STORAGE;

              /* Outport: '<Root>/Vnx_asw_batt_stt' */
              rtVnx_asw_batt_stt = 12U;

              /* Outport: '<Root>/Vbx_asw_enable' */
              rtVbx_asw_enable = true;

              /* Outport: '<Root>/Vnx_asw_mode' */
              rtVnx_asw_mode = 2U;

              /* Outport: '<Root>/Vbx_asw_act_bal_stt' */
              rtVbx_asw_act_bal_stt = false;

              /* Outport: '<Root>/Vbx_asw_pas_bal_stt' */
              rtVbx_asw_pas_bal_stt = true;
            }

            /* case IN_STORAGE: */
          } else if (rtVxx_bsw_max_cell_volt <= rtVxx_bsw_storage_mode_volt) {
            rtDW_l.Vnx_asw_sleep_timer_ticks =
              rtDW_l.Vnx_asw_storage_target_ticks;
            rtDW_l.is_SLEEP = IN_NORMAL_SLEEP;

            /* Outport: '<Root>/Vnx_asw_batt_stt' */
            rtVnx_asw_batt_stt = 11U;
          }
        }
        break;

       default:
        /* case IN_STANDBY: */
        STANDBY();
        break;
      }
    }

    /* End of Chart: '<S1>/asw_batt_stt_machine' */
  }

  /* End of Inport: '<Root>/asw_batt_stt_machine_enable' */
  /* End of Outputs for SubSystem: '<Root>/asw_batt_stt_machine_100ms' */
}

/* Model initialize function */
void asw_batt_stt_machine_V002_initialize(void)
{
  /* (no initialization code required) */
}

/*
 * File trailer for generated code.
 *
 * [EOF]
 */
