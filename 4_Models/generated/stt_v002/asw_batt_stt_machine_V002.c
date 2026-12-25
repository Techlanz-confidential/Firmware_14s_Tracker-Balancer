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
#define Nnx_asw_tmr_sleep              ((uint16_T)1200U) /* Standby to Sleep: 120 s, as generated */
#define Nnx_asw_tmr_60s                ((uint16_T)600U)

/*
 * HAND EDITS TO THE GENERATED CODE. Mirror these in Simulink before regenerating.
 *
 * The slope input is now the 5 s / 25 s average slope of V003, and Charge and
 * Discharge are left on what the voltage did (net movement), not on one slope
 * sample. No threshold depends on the chemistry's full voltage (4.19 V is gone).
 * Steps are 0.1 s. Tuned on the 12S LiHV logs of 2026-12-24 and 2026-12-25.
 *
 * With rtVbx_asw_chem_lipo (4.2 V cells) the chart runs on the conditions MATLAB generated,
 * unchanged, with the original 1 s slope (released on VWL_VTG_Prod). Everything below is LiHV.
 *
 * With rtVbx_asw_current_based the same states are entered and left on the pack
 * current instead, with the conditions of asw_batt_stt_machine_current_based_V001.
 */
#define STT_CUR_ENTER_A      (0.2F)     /* A for 3 s: Charge (+) or Discharge (-)         */
#define STT_CUR_EXIT_A       (0.1F)     /* A: under this for 3 s ends either; wakes Sleep */
#define STT_CUR_EXIT_STEPS   (30U)
#define STT_SLOPE_ENTER      (0.00015F) /* V/s: rising 3 s = Charge, falling 300 s = Discharge */
#define STT_SLOPE_LOAD       (0.0007F)  /* V/s faster than the settling, 1.5 s = Discharge          */
#define STT_SLOPE_LOAD_QUIET (0.00035F) /* ... the same on a pack that was quiet: a 12 mV step      */
#define STT_SLOPE_QUIET      (0.0001F)  /* V/s: quiet is under this ...                             */
#define STT_QUIET_FULL       (600)      /* ... counted up 1 a step, down 2 a step while it is not   */
#define STT_QUIET_MIN        (300)      /* ... for 30 s; so a load has 15 s to show                 */
#define STT_SETTLE_MAX       (0.0012F)  /* V/s: a cell never settles faster than this               */
/* A LiHV cell settles downwards for minutes after a charge, without any load. The
 * settling only ever slows down, while a load makes the voltage fall faster again. So
 * Standby remembers the slowest fall since the charge ended, and a load is what falls
 * STT_SLOPE_LOAD faster than that. The rebound after a Discharge is treated the same
 * way for Charge; there the memory fades (100 s), so a slow charge is still seen. */
#define STT_REBOUND_FADE     (0.999F)   /* a step */
#define STT_DSG_DET_FULL     (3000)     /* detection count: 1 a step, or ...                    */
#define STT_DSG_DET_LOAD     (200)      /* ... 200 a step on a load step or a load current      */
#define STT_CHG_STEP         (0.002F)   /* V/s: a charger step soon after Discharge       */
#define STT_CHG_AVG_GAIN     (0.005F)   /* Charge: 20 s average for the CV phase          */
#define STT_CHG_RISE_V       (0.0004F)  /* Charge: leave if that average rose under 0.4 mV */
#define STT_CHG_FLAT_STEPS   (1800U)    /* ... over a 180 s window                        */
#define STT_CHG_TAIL_STEPS   (1200U)    /* ... and over its last 60 s: a charger that starts
                                         * or ends balancing shifts the mean by some mV   */
#define STT_CHG_DROP_V       (0.012F)   /* Charge: 12 mV under the peak ...               */
#define STT_CHG_DROP_STEPS   (40U)      /* ... for 4 s means the charger is gone          */
#define STT_DSG_FALL_V       (0.002F)   /* Discharge: a fall of 2 mV confirms the load    */
#define STT_DSG_FLAT_STEPS   (600U)     /* Discharge: leave after 60 s without that fall  */
#define STT_DSG_RISE_V       (0.008F)   /* Discharge: 8 mV above the lowest voltage ...   */
#define STT_DSG_RISE_STEPS   (300U)     /* ... and 30 s without a fall: the load is gone  */
#define STT_DSG_SAG_V        (0.015F)   /* Discharge: the load dropped the voltage by this or more
                                         * (SOC model, HAND EDIT 4) ...                   */
#define STT_DSG_BACK         (0.85F)    /* ... and less than this part came back: it was only
                                         * reduced (throttle), not removed: not over ...  */
#define STT_DSG_LOAD_STEPS   (1800U)    /* ... before 180 s without a fall                */
#define STT_RELAX_STEPS      (100)      /* 10 s after Charge: the charger's own IR step   */
#define STT_REBOUND_STEPS    (1800)     /* 180 s after Discharge: rebound is not a charge */
#define STT_REBOUND_STEP_OK  (-1200)    /* a charger step counts 60 s after Discharge     */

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
    if (!rtVbx_asw_chem_lipo) {
      rtDW_l.Vnx__asw_chg_det_cont = 0;
      rtDW_l.Vnx_asw_discharge_det_cont = 0;
    }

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
    if (rtDW_l.Vnx_asw_discharge_det_cont >= (rtVbx_asw_chem_lipo ? 30 :
         STT_DSG_DET_FULL)) {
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
    } else if (rtVbx_asw_chem_lipo && (rtVxx_asw_filtered_voltage_deri > 0.01F) &&
               (rtDW_l.Vnx__asw_chg_det_cont > 0)) {
      guard2 = true;
    } else if (rtVbx_asw_chem_lipo && (rtVxx_asw_filtered_voltage_deri < -0.01F) &&
               (rtDW_l.Vnx_asw_discharge_det_cont > 0)) {
      guard1 = true;
    } else if ((!rtVbx_asw_chem_lipo) && (!rtVbx_asw_current_based) &&
               (rtVxx_asw_filtered_voltage_deri > STT_CHG_STEP) &&
               (rtDW_l.Vnx__asw_chg_det_cont > STT_REBOUND_STEP_OK) &&
               (rtDW_l.Vnx__asw_chg_det_cont != 0)) {
      guard2 = true;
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
        rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
      if (rtVbx_asw_chem_lipo) {
        if (rtDW_l.Vnx__asw_chg_det_cont < 0) {
          rtDW_l.Vnx__asw_chg_det_cont++;
        }

        if (rtDW_l.Vnx_asw_discharge_det_cont < 0) {
          rtDW_l.Vnx_asw_discharge_det_cont++;
        }

        if ((rtVxx_asw_filtered_voltage_deri > 0.0005F) &&
            (rtDW_l.Vnx__asw_chg_det_cont >= 0)) {
          rtDW_l.Vnx__asw_chg_det_cont++;
        } else if ((rtVxx_asw_filtered_voltage_deri < 0.0005F) &&
                   (rtDW_l.Vnx__asw_chg_det_cont >= 0)) {
          rtDW_l.Vnx__asw_chg_det_cont = 0;
        }

        if ((rtVxx_asw_filtered_voltage_deri < -0.0005F) &&
            (rtDW_l.Vnx_asw_discharge_det_cont >= 0)) {
          rtDW_l.Vnx_asw_discharge_det_cont++;
        } else if ((rtVxx_asw_filtered_voltage_deri > -0.0005F) &&
                   (rtDW_l.Vnx_asw_discharge_det_cont >= 0)) {
          rtDW_l.Vnx_asw_discharge_det_cont = 0;
        }
      } else if (rtVbx_asw_current_based) {
        rtDW_l.Vnx__asw_chg_det_cont = (int16_T)((rtVxx_bsw_batt_current >
          STT_CUR_ENTER_A) ? ((rtDW_l.Vnx__asw_chg_det_cont > 0) ?
          (rtDW_l.Vnx__asw_chg_det_cont + 1) : 1) : 0);
        rtDW_l.Vnx_asw_discharge_det_cont = (int16_T)((rtVxx_bsw_batt_current <
          -STT_CUR_ENTER_A) ? ((rtDW_l.Vnx_asw_discharge_det_cont > 0) ?
          (rtDW_l.Vnx_asw_discharge_det_cont + STT_DSG_DET_LOAD) :
          STT_DSG_DET_LOAD) : 0);
      } else {
      rtDW_l.Vxx_asw_rebound_slope *= STT_REBOUND_FADE;
      if (rtVxx_asw_filtered_voltage_deri < rtDW_l.Vxx_asw_rebound_slope) {
        rtDW_l.Vxx_asw_rebound_slope = fmaxf(rtVxx_asw_filtered_voltage_deri,
          0.0F);
      }

      if (rtDW_l.Vnx__asw_chg_det_cont < 0) {
        if (rtDW_l.Vnx__asw_chg_det_cont <= STT_REBOUND_STEP_OK) {
          rtDW_l.Vxx_asw_rebound_slope = fmaxf(rtVxx_asw_filtered_voltage_deri,
            0.0F);
        }

        rtDW_l.Vnx__asw_chg_det_cont++;
      }

      if ((rtDW_l.Vnx_asw_discharge_det_cont < 0) ||
          (rtVxx_asw_filtered_voltage_deri > rtDW_l.Vxx_asw_settle_slope)) {
        rtDW_l.Vxx_asw_settle_slope = fmaxf(-STT_SETTLE_MAX, fminf
          (rtVxx_asw_filtered_voltage_deri, 0.0F));
      }

      if (rtDW_l.Vnx_asw_discharge_det_cont < 0) {
        rtDW_l.Vnx_asw_discharge_det_cont++;
      }

      /* Inport: '<Root>/Vxx_asw_filtered_voltage_derivative' */
      if (rtDW_l.Vnx__asw_chg_det_cont >= 0) {
        rtDW_l.Vnx__asw_chg_det_cont = (int16_T)
          ((rtVxx_asw_filtered_voltage_deri > rtDW_l.Vxx_asw_rebound_slope +
            STT_SLOPE_ENTER) ?
           (rtDW_l.Vnx__asw_chg_det_cont + 1) : 0);
      }

      if (fabsf(rtVxx_asw_filtered_voltage_deri) < STT_SLOPE_QUIET) {
        if (rtDW_l.Vnx_asw_quiet_cont < STT_QUIET_FULL) {
          rtDW_l.Vnx_asw_quiet_cont++;
        }
      } else if (rtDW_l.Vnx_asw_quiet_cont > 1) {
        rtDW_l.Vnx_asw_quiet_cont -= 2;
      }

      if (rtDW_l.Vnx_asw_discharge_det_cont >= 0) {
        rtDW_l.Vnx_asw_discharge_det_cont = (int16_T)
          ((rtVxx_asw_filtered_voltage_deri < -STT_SLOPE_ENTER) ?
           (rtDW_l.Vnx_asw_discharge_det_cont +
            ((rtVxx_asw_filtered_voltage_deri < rtDW_l.Vxx_asw_settle_slope -
              ((rtDW_l.Vnx_asw_quiet_cont >= STT_QUIET_MIN) ?
               STT_SLOPE_LOAD_QUIET : STT_SLOPE_LOAD)) ?
             STT_DSG_DET_LOAD : 1)) : 0);
      }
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
      if (!rtVbx_asw_chem_lipo) {
        rtDW_l.Vnx__asw_chg_det_cont = 0;
        rtDW_l.Vnx_asw_discharge_det_cont = 0;
        rtDW_l.Vnx_asw_chg_ext_cont = 0U;
      }

      rtDW_l.Vnx_asw_quiet_cont = 0;
      rtDW_l.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
      rtDW_l.Vxx_asw_chg_avg_volt = rtVxx_asw_filtered_voltage;
      rtDW_l.Vxx_asw_chg_mark_volt = rtVxx_asw_filtered_voltage;
      rtDW_l.Vnx_asw_chg_fall_cont = 0U;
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
      if (!rtVbx_asw_chem_lipo) {
        rtDW_l.Vnx__asw_chg_det_cont = 0;
        rtDW_l.Vnx_asw_discharge_det_cont = 0;
        rtDW_l.Vnx_asw_discharge_ext_cont = 0U;
      }

      rtDW_l.Vnx_asw_quiet_cont = 0;
      rtDW_l.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
      rtDW_l.Vxx_asw_dsg_low_volt = rtVxx_asw_filtered_voltage;
      rtDW_l.Vxx_asw_dsg_low_sag = rtVxx_asw_load_sag;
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
  boolean_T exit_now = false;          /* HAND EDIT: Charge or Discharge ends */
  boolean_T still_loaded = false;      /* HAND EDIT: the load was reduced, not removed */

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
      rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
        if (rtVbx_asw_chem_lipo) {
          exit_now = (((rtDW_l.Vnx_asw_chg_ext_cont >= 100) && (rtVxx_asw_filtered_voltage
                         <= 4.19F)) || ((rtDW_l.Vnx_asw_chg_ext_cont >= 250) &&
                       (rtVxx_asw_filtered_voltage > 4.19F)) ||
                      (rtVxx_asw_filtered_voltage_deri < -0.0005F));
          rtDW_l.Vnx_asw_chg_ext_cont = (uint16_T)(((!exit_now) &&
            (rtVxx_asw_filtered_voltage_deri < ((rtVxx_asw_filtered_voltage <= 4.19F) ? 0.0001F :
             1.0E-5F))) ? (rtDW_l.Vnx_asw_chg_ext_cont + 1) : 0);
        } else if (rtVbx_asw_current_based) {
          rtDW_l.Vnx_asw_chg_fall_cont = 0U;
          rtDW_l.Vnx_asw_chg_ext_cont = (uint16_T)((rtVxx_bsw_batt_current <
            STT_CUR_EXIT_A) ? (rtDW_l.Vnx_asw_chg_ext_cont + 1) : 0);
        } else {
          if (rtVxx_asw_filtered_voltage > rtDW_l.Vxx_asw_ref_volt) {
            rtDW_l.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
          }

          rtDW_l.Vxx_asw_chg_avg_volt += STT_CHG_AVG_GAIN *
            (rtVxx_asw_filtered_voltage - rtDW_l.Vxx_asw_chg_avg_volt);
          rtDW_l.Vnx_asw_chg_ext_cont++;
          if (rtDW_l.Vnx_asw_chg_ext_cont == STT_CHG_TAIL_STEPS) {
            rtDW_l.Vxx_asw_chg_tail_volt = rtDW_l.Vxx_asw_chg_avg_volt;
          }

          if ((rtDW_l.Vnx_asw_chg_ext_cont >= STT_CHG_FLAT_STEPS) &&
              (rtDW_l.Vxx_asw_chg_avg_volt >= fminf
               (rtDW_l.Vxx_asw_chg_mark_volt, rtDW_l.Vxx_asw_chg_tail_volt) +
               STT_CHG_RISE_V)) {
            rtDW_l.Vxx_asw_chg_mark_volt = rtDW_l.Vxx_asw_chg_avg_volt;
            rtDW_l.Vnx_asw_chg_ext_cont = 0U;
          }
        }

        if ((!rtVbx_asw_chem_lipo) && (!rtVbx_asw_current_based) &&
            (rtVxx_asw_filtered_voltage < rtDW_l.Vxx_asw_ref_volt - STT_CHG_DROP_V)) {
          rtDW_l.Vnx_asw_chg_fall_cont++;
        } else {
          rtDW_l.Vnx_asw_chg_fall_cont = 0U;
        }

        if (!rtVbx_asw_chem_lipo) {
          exit_now = ((rtDW_l.Vnx_asw_chg_ext_cont >= (rtVbx_asw_current_based ?
            STT_CUR_EXIT_STEPS : STT_CHG_FLAT_STEPS)) ||
                      (rtDW_l.Vnx_asw_chg_fall_cont >= STT_CHG_DROP_STEPS));
        }

        if (exit_now) {
          rtDW_l.Vnx_asw_discharge_det_cont = (int16_T)(rtVbx_asw_chem_lipo ? -200 : -STT_RELAX_STEPS);
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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

       case IN_CONFIG_CONFIRMATION:
        if (rtDW_l.Vnx_asw_config_confirm_tmr >= 30) {
          /* Outport: '<Root>/Vbx_asw_config_accept_flag' */
          rtVbx_asw_config_accept_flag = false;
          rtDW_l.Vbx_asw_config_pending_flag = false;
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
        if (rtVbx_asw_chem_lipo) {
          exit_now = ((rtDW_l.Vnx_asw_discharge_ext_cont >= 100) ||
                      (rtVxx_asw_filtered_voltage_deri > 0.0005F));
          rtDW_l.Vnx_asw_discharge_ext_cont = (uint16_T)(((!exit_now) &&
            (rtVxx_asw_filtered_voltage_deri > -0.0001F)) ?
            (rtDW_l.Vnx_asw_discharge_ext_cont + 1) : 0);
        } else if (rtVbx_asw_current_based) {
          rtDW_l.Vnx_asw_discharge_ext_cont = (uint16_T)((rtVxx_bsw_batt_current >
            -STT_CUR_EXIT_A) ? (rtDW_l.Vnx_asw_discharge_ext_cont + 1) : 0);
        } else {
        if (rtVxx_asw_filtered_voltage > rtDW_l.Vxx_asw_ref_volt) {
          rtDW_l.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
        }

        if (rtVxx_asw_filtered_voltage <= rtDW_l.Vxx_asw_ref_volt -
            STT_DSG_FALL_V) {
          rtDW_l.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
          rtDW_l.Vxx_asw_dsg_low_volt = rtVxx_asw_filtered_voltage;
          rtDW_l.Vxx_asw_dsg_low_sag = rtVxx_asw_load_sag;
          rtDW_l.Vnx_asw_discharge_ext_cont = 0U;
        } else {
          rtDW_l.Vnx_asw_discharge_ext_cont++;
        }

        still_loaded = ((rtDW_l.Vxx_asw_dsg_low_sag >= STT_DSG_SAG_V) &&
                        (rtVxx_asw_filtered_voltage < rtDW_l.Vxx_asw_dsg_low_volt +
                         STT_DSG_BACK * rtDW_l.Vxx_asw_dsg_low_sag));
        }

        if (!rtVbx_asw_chem_lipo) {
          exit_now = ((rtDW_l.Vnx_asw_discharge_ext_cont >= (rtVbx_asw_current_based ?
            STT_CUR_EXIT_STEPS : (still_loaded ?
            STT_DSG_LOAD_STEPS : STT_DSG_FLAT_STEPS))) ||
            ((!rtVbx_asw_current_based) && (!still_loaded) &&
             (rtDW_l.Vnx_asw_discharge_ext_cont >= STT_DSG_RISE_STEPS) &&
             (rtVxx_asw_filtered_voltage >= rtDW_l.Vxx_asw_dsg_low_volt +
              STT_DSG_RISE_V)));
        }

        if (exit_now) {
          rtDW_l.Vnx__asw_chg_det_cont = (int16_T)(rtVbx_asw_chem_lipo ? -200 : -STT_REBOUND_STEPS);
          rtDW_l.Vxx_asw_settle_slope = 0.0F;
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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

       case IN_OTA_UPDATE:
        if (!rtVbx_bsw_ota_update) {
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
             (rtVbx_asw_current_based ? rtVxx_bsw_batt_current * 0.005F :
              rtVxx_asw_filtered_voltage_deri) > 0.0005F)) {
          rtDW_l.Vnx_asw_soc_sleep_ext = rtVnx_asw_soc_percent;
          rtDW_l.Vnx_asw_quiet_cont = 0;
          rtDW_l.is_SLEEP = IN_NO_ACTIVE_CHILD;
          rtDW_l.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' incorporates:
           *  Inport: '<Root>/Vnx_asw_soc_percent'
           */
          rtVnx_asw_batt_stt = 0U;
          rtDW_l.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
