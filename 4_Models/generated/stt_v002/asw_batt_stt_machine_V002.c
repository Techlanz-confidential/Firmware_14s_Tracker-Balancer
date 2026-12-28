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

/* IBIS HAND EDIT. Preserve this integration when replacing the Simulink export. */
#include "../../bms/bms_models.h"
/*
 * LiPo: BatteryState_LiPoStep -> guard the previous slope -> BatteryState_Step
 * LiHV: VoltageSoc_Step -> BatteryState_Step with the updated slope
 * Shunt: CurrentSoc_Step -> BatteryState_Step with the latest measured A
 * All three map min/max cell mV to volts here and advance V002 exactly once.
 */
/* The build decides what the chart detects by, so these inputs are constants and the compiler drops the
 * other branches. The current build has no voltage model: its slope inputs are 0, its SOC is the coulomb
 * counter's. In the voltage build soc_v003 owns them. */
#define rtVbx_asw_current_based ((boolean_T)BMS_CURRENT_SENSING)
#if BMS_CURRENT_SENSING
#define rtVbx_asw_chem_lipo             ((boolean_T)0)
#define rtVxx_asw_filtered_voltage      (0.0F)
#define rtVxx_asw_filtered_voltage_deri (0.0F)
#define rtVxx_asw_load_sag              (0.0F)
#endif

/* Chart state has its own name, separate from the selected SOC estimator. */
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
 * sample. LiPo retains its own CV threshold.
 * Steps are 0.1 s. Tuned on the 12S LiHV logs of 2026-12-24 and 2026-12-25.
 *
 * With rtVbx_asw_chem_lipo (4.2 V cells) the chart runs on the conditions MATLAB generated,
 * unchanged, with the original 1 s slope (released on VWL_VTG_Prod). See the LiPo block below.
 *
 * With rtVbx_asw_current_based the same states are entered and left on the pack
 * current instead, with the conditions of asw_batt_stt_machine_current_based_V001.
 */
/* HAND EDIT. One awake step is 100 ms. These are classification rules,
 * independent of the hardware protection settings. Keep signed counter limits. */
#define STT_CHARGE_STEPS (30)           /* 3 s nominal */
#define STT_WAKE_SLOPE (0.0005F)        /* common sleep threshold */
#define LIPO_DIRECTION_V_PER_S (0.0005F)
#define LIPO_FAST_STEP_V_PER_S (0.01F)
#define LIPO_FLAT_V_PER_S (0.0001F)
#define LIPO_CV_FLAT_V_PER_S (1.0E-5F)
#define LIPO_DISCHARGE_STEPS (30)       /* 3 s nominal */
#define LIPO_CHARGE_EXIT_STEPS (100)    /* 10 s */
#define LIPO_CV_EXIT_STEPS (250)        /* 25 s above the CV boundary */
#define LIPO_DISCHARGE_EXIT_STEPS (100) /* 10 s */
#define LIPO_INHIBIT_STEPS (200)        /* preload the opposite counter by -20 s */
#define LIPO_CHG_DROP_V       (0.0003F) /* clamp drops > 0.3 mV below peak (< -0.5 mV/s)   */
#define LIPO_CHG_HOLD_STEPS   (50u)     /* bridge charger/balance pauses up to 5.0 s        */
#define LIPO_SLEEP_WAKE_STEPV (0.010F)  /* 10 mV shift in Sleep triggers fast wake          */
#define LIPO_DSG_RISE_STEPS    (20u)      /* 2 s of rise before leaving Discharge        */
#define LIPO_DSG_FLAT_STEPS    (150u)     /* 15 s flat hold (+10 s chart exit = 25 s)    */
#define LIPO_DSG_HOLD_SLOPE    (-0.0002F) /* V/s: resets the chart's exit counter only   */
#define LIPO_DSG_REBOUND_STEPS (600u)     /* 60 s: no Charge from post-load rebound      */
#define LIPO_CHG_RELAX_STEPS   (250u)     /* 25 s: no Discharge from post-charge relaxing */
#define LIPO_CHG_FLAT_STEPS    (600u)     /* 60 s window for a slow charge to rise ...   */
#define LIPO_CHG_RISE_V        (0.001F)   /* ... 1 mV (0.017 mV/s) in filtered voltage   */
#define LIPO_CHG_HOLD_SLOPE    (0.0002F)  /* V/s: resets the chart's exit counter only   */
#define LIPO_CHG_CV_V          (4.19F)    /* the chart's own CV-termination voltage      */
#define LIPO_CHG_DIP_V         (0.003F)   /* a fall under 3 mV from the peak is a dip ... */
#define LIPO_CHG_FALL_STEPS    (50u)      /* ... held for at most 5 s                     */

/* Current classification. Both chemistries share current thresholds. */
#define STT_CUR_ENTER_A      (0.2F)     /* Charge: 30 steps. Discharge: 3000 / 200 = 15 steps. */
#define STT_CUR_EXIT_A       (0.1F)     /* A: under this for 3 s ends either; wakes Sleep */
#define STT_CUR_EXIT_STEPS   (30U)
/* LiHV slope and time windows. The current branch also uses the weighted
 * discharge counter below. Preserve that weighting when reviewing timing. */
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
ChartState chartState;

/* Real-time model */
static ChartModel chartModelStorage;
ChartModel *const chartModel = &chartModelStorage;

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
  if ((chartState.Vnx_asw_standby_tmr == 0) && (!rtVbx_asw_ble_conn) &&
      (!rtVbx_bsw_act_bal_en) && (!rtVbx_bsw_pas_bal_en)) {
    chartState.is_c3_asw_batt_stt_machine_V002 = IN_SLEEP;
    if (!rtVbx_asw_chem_lipo) {
      chartState.Vnx__asw_chg_det_cont = 0;
      chartState.Vnx_asw_discharge_det_cont = 0;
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
      chartState.Vnx_asw_storage_target_ticks = (uint8_T)qY_0;
    } else {
      chartState.Vnx_asw_storage_target_ticks = MAX_uint8_T;
    }

    /* Inport: '<Root>/Vnx_asw_soc_percent' */
    /* MW:begin MISRA2012:D4.1 CERT-C:INT30-C 'Justifying MISRA CPP rule violation' */
    qY = (uint32_T)rtVnx_asw_soc_percent - /*MW:OvSatOk*/
      chartState.Vnx_asw_soc_sleep_ext;

    /* MW:end MISRA2012:D4.1 CERT-C:INT30-C */
    if (qY > rtVnx_asw_soc_percent) {
      qY = 0U;
    }

    /* End of Inport: '<Root>/Vnx_asw_soc_percent' */
    if ((int32_T)qY > 2) {
      chartState.Vnx_asw_sleep_timer_ticks = 0U;
    }

    chartState.is_SLEEP = IN_NORMAL_SLEEP;

    /* Outport: '<Root>/Vnx_asw_batt_stt' */
    rtVnx_asw_batt_stt = 11U;
  } else {
    guard1 = false;
    guard2 = false;
    if (chartState.Vnx_asw_discharge_det_cont >= (rtVbx_asw_chem_lipo ? LIPO_DISCHARGE_STEPS :
         STT_DSG_DET_FULL)) {
      chartState.Vnx_asw_discharge_det_cont = 0;
      guard1 = true;
    } else if (chartState.Vnx__asw_chg_det_cont >= STT_CHARGE_STEPS) {
      chartState.Vnx__asw_chg_det_cont = 0;
      guard2 = true;
    } else if (chartState.Vbx_asw_config_pending_flag && rtVbx_asw_ble_conn &&
               (rtVnx_bsw_button_time >= 3)) {
      chartState.is_c3_asw_batt_stt_machine_V002 = IN_CONFIG_CONFIRMATION;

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
      chartState.Vnx_asw_config_confirm_tmr = 0U;

      /* Outport: '<Root>/Vbx_asw_config_accept_flag' */
      rtVbx_asw_config_accept_flag = true;
    } else if (rtVbx_asw_ble_conn && rtVbx_bsw_ota_update) {
      chartState.is_c3_asw_batt_stt_machine_V002 = IN_OTA_UPDATE;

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
    } else if (rtVbx_asw_chem_lipo && (rtVxx_asw_filtered_voltage_deri > LIPO_FAST_STEP_V_PER_S) &&
               (chartState.Vnx__asw_chg_det_cont > 0)) {
      guard2 = true;
    } else if (rtVbx_asw_chem_lipo && (rtVxx_asw_filtered_voltage_deri < -LIPO_FAST_STEP_V_PER_S) &&
               (chartState.Vnx_asw_discharge_det_cont > 0)) {
      guard1 = true;
    } else if ((!rtVbx_asw_chem_lipo) && (!rtVbx_asw_current_based) &&
               (rtVxx_asw_filtered_voltage_deri > STT_CHG_STEP) &&
               (chartState.Vnx__asw_chg_det_cont > STT_REBOUND_STEP_OK) &&
               (chartState.Vnx__asw_chg_det_cont != 0)) {
      guard2 = true;
    } else {
      if (chartState.Vnx_asw_standby_tmr > 0) {
        qY_0 = (int32_T)(chartState.Vnx_asw_standby_tmr - /*MW:OvSatOk*/ 1U);
        if (chartState.Vnx_asw_standby_tmr - 1U > chartState.Vnx_asw_standby_tmr) {
          qY_0 = 0;
        }

        chartState.Vnx_asw_standby_tmr = (uint16_T)qY_0;
      }

      /* Inport: '<Root>/Vnx_bsw_button_time' */
      if (rtVnx_bsw_button_time > 0) {
        chartState.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

        /* Outport: '<Root>/Vbx_asw_enable' */
        rtVbx_asw_enable = true;

        /* Outport: '<Root>/Vbx_asw_buck_en' */
        rtVbx_asw_buck_en = true;
      }

      /* End of Inport: '<Root>/Vnx_bsw_button_time' */

      /* Outport: '<Root>/Vbx_asw_enable' */
      rtVbx_asw_enable = ((chartState.Vnx_asw_standby_tmr != Nnx_asw_tmr_60s) &&
                          rtVbx_asw_enable);

      /* Outport: '<Root>/Vbx_asw_buck_en' */
      rtVbx_asw_buck_en = (((chartState.Vnx_asw_standby_tmr != 0) ||
                            rtVbx_asw_ble_conn) && rtVbx_asw_buck_en);
      if (rtVbx_asw_chem_lipo) {
        if (chartState.Vnx__asw_chg_det_cont < 0) {
          chartState.Vnx__asw_chg_det_cont++;
        }

        if (chartState.Vnx_asw_discharge_det_cont < 0) {
          chartState.Vnx_asw_discharge_det_cont++;
        }

        if ((rtVxx_asw_filtered_voltage_deri > LIPO_DIRECTION_V_PER_S) &&
            (chartState.Vnx__asw_chg_det_cont >= 0)) {
          chartState.Vnx__asw_chg_det_cont++;
        } else if ((rtVxx_asw_filtered_voltage_deri < LIPO_DIRECTION_V_PER_S) &&
                   (chartState.Vnx__asw_chg_det_cont >= 0)) {
          chartState.Vnx__asw_chg_det_cont = 0;
        }

        if ((rtVxx_asw_filtered_voltage_deri < -LIPO_DIRECTION_V_PER_S) &&
            (chartState.Vnx_asw_discharge_det_cont >= 0)) {
          chartState.Vnx_asw_discharge_det_cont++;
        } else if ((rtVxx_asw_filtered_voltage_deri > -LIPO_DIRECTION_V_PER_S) &&
                   (chartState.Vnx_asw_discharge_det_cont >= 0)) {
          chartState.Vnx_asw_discharge_det_cont = 0;
        }
      } else if (rtVbx_asw_current_based) {
        chartState.Vnx__asw_chg_det_cont = (int16_T)((rtVxx_bsw_batt_current >
          STT_CUR_ENTER_A) ? ((chartState.Vnx__asw_chg_det_cont > 0) ?
          (chartState.Vnx__asw_chg_det_cont + 1) : 1) : 0);
        chartState.Vnx_asw_discharge_det_cont = (int16_T)((rtVxx_bsw_batt_current <
          -STT_CUR_ENTER_A) ? ((chartState.Vnx_asw_discharge_det_cont > 0) ?
          (chartState.Vnx_asw_discharge_det_cont + STT_DSG_DET_LOAD) :
          STT_DSG_DET_LOAD) : 0);
      } else {
      chartState.Vxx_asw_rebound_slope *= STT_REBOUND_FADE;
      if (rtVxx_asw_filtered_voltage_deri < chartState.Vxx_asw_rebound_slope) {
        chartState.Vxx_asw_rebound_slope = fmaxf(rtVxx_asw_filtered_voltage_deri,
          0.0F);
      }

      if (chartState.Vnx__asw_chg_det_cont < 0) {
        if (chartState.Vnx__asw_chg_det_cont <= STT_REBOUND_STEP_OK) {
          chartState.Vxx_asw_rebound_slope = fmaxf(rtVxx_asw_filtered_voltage_deri,
            0.0F);
        }

        chartState.Vnx__asw_chg_det_cont++;
      }

      if ((chartState.Vnx_asw_discharge_det_cont < 0) ||
          (rtVxx_asw_filtered_voltage_deri > chartState.Vxx_asw_settle_slope)) {
        chartState.Vxx_asw_settle_slope = fmaxf(-STT_SETTLE_MAX, fminf
          (rtVxx_asw_filtered_voltage_deri, 0.0F));
      }

      if (chartState.Vnx_asw_discharge_det_cont < 0) {
        chartState.Vnx_asw_discharge_det_cont++;
      }

      /* Inport: '<Root>/Vxx_asw_filtered_voltage_derivative' */
      if (chartState.Vnx__asw_chg_det_cont >= 0) {
        chartState.Vnx__asw_chg_det_cont = (int16_T)
          ((rtVxx_asw_filtered_voltage_deri > chartState.Vxx_asw_rebound_slope +
            STT_SLOPE_ENTER) ?
           (chartState.Vnx__asw_chg_det_cont + 1) : 0);
      }

      if (fabsf(rtVxx_asw_filtered_voltage_deri) < STT_SLOPE_QUIET) {
        if (chartState.Vnx_asw_quiet_cont < STT_QUIET_FULL) {
          chartState.Vnx_asw_quiet_cont++;
        }
      } else if (chartState.Vnx_asw_quiet_cont > 1) {
        chartState.Vnx_asw_quiet_cont -= 2;
      }

      if (chartState.Vnx_asw_discharge_det_cont >= 0) {
        chartState.Vnx_asw_discharge_det_cont = (int16_T)
          ((rtVxx_asw_filtered_voltage_deri < -STT_SLOPE_ENTER) ?
           (chartState.Vnx_asw_discharge_det_cont +
            ((rtVxx_asw_filtered_voltage_deri < chartState.Vxx_asw_settle_slope -
              ((chartState.Vnx_asw_quiet_cont >= STT_QUIET_MIN) ?
               STT_SLOPE_LOAD_QUIET : STT_SLOPE_LOAD)) ?
             STT_DSG_DET_LOAD : 1)) : 0);
      }
      }

      /* End of Inport: '<Root>/Vxx_asw_filtered_voltage_derivative' */

      /* Inport: '<Root>/Vbx_bsw_app_config_request' */
      chartState.Vbx_asw_config_pending_flag = (rtVbx_bsw_app_config_request ||
        chartState.Vbx_asw_config_pending_flag);
      chartState.Vbx_asw_config_pending_flag =
        (((!chartState.Vbx_asw_config_pending_flag) || rtVbx_asw_ble_conn) &&
         chartState.Vbx_asw_config_pending_flag);
    }

    if (guard2) {
      if (!rtVbx_asw_chem_lipo) {
        chartState.Vnx__asw_chg_det_cont = 0;
        chartState.Vnx_asw_discharge_det_cont = 0;
        chartState.Vnx_asw_chg_ext_cont = 0U;
      }

      chartState.Vnx_asw_quiet_cont = 0;
      chartState.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
      chartState.Vxx_asw_chg_avg_volt = rtVxx_asw_filtered_voltage;
      chartState.Vxx_asw_chg_mark_volt = rtVxx_asw_filtered_voltage;
      chartState.Vnx_asw_chg_fall_cont = 0U;
      chartState.is_c3_asw_batt_stt_machine_V002 = IN_CHARGE;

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
        chartState.Vnx__asw_chg_det_cont = 0;
        chartState.Vnx_asw_discharge_det_cont = 0;
        chartState.Vnx_asw_discharge_ext_cont = 0U;
      }

      chartState.Vnx_asw_quiet_cont = 0;
      chartState.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
      chartState.Vxx_asw_dsg_low_volt = rtVxx_asw_filtered_voltage;
      chartState.Vxx_asw_dsg_low_sag = rtVxx_asw_load_sag;
      chartState.is_c3_asw_batt_stt_machine_V002 = IN_DISCHARGE;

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
    if (chartState.is_active_c3_asw_batt_stt_machi == 0U) {
      chartState.is_active_c3_asw_batt_stt_machi = 1U;
      chartState.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

      /* Outport: '<Root>/Vnx_asw_batt_stt' */
      rtVnx_asw_batt_stt = 0U;
      chartState.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
      switch (chartState.is_c3_asw_batt_stt_machine_V002) {
       case IN_CHARGE:
        if (rtVbx_asw_chem_lipo) {
          exit_now = (((chartState.Vnx_asw_chg_ext_cont >= LIPO_CHARGE_EXIT_STEPS) && (rtVxx_asw_filtered_voltage
                         <= LIPO_CHG_CV_V)) || ((chartState.Vnx_asw_chg_ext_cont >= LIPO_CV_EXIT_STEPS) &&
                       (rtVxx_asw_filtered_voltage > LIPO_CHG_CV_V)) ||
                      (rtVxx_asw_filtered_voltage_deri < -LIPO_DIRECTION_V_PER_S));
          chartState.Vnx_asw_chg_ext_cont = (uint16_T)(((!exit_now) &&
            (rtVxx_asw_filtered_voltage_deri < ((rtVxx_asw_filtered_voltage <= LIPO_CHG_CV_V) ? LIPO_FLAT_V_PER_S :
             LIPO_CV_FLAT_V_PER_S))) ? (chartState.Vnx_asw_chg_ext_cont + 1) : 0);
        } else if (rtVbx_asw_current_based) {
          chartState.Vnx_asw_chg_fall_cont = 0U;
          chartState.Vnx_asw_chg_ext_cont = (uint16_T)((rtVxx_bsw_batt_current <
            STT_CUR_EXIT_A) ? (chartState.Vnx_asw_chg_ext_cont + 1) : 0);
        } else {
          if (rtVxx_asw_filtered_voltage > chartState.Vxx_asw_ref_volt) {
            chartState.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
          }

          chartState.Vxx_asw_chg_avg_volt += STT_CHG_AVG_GAIN *
            (rtVxx_asw_filtered_voltage - chartState.Vxx_asw_chg_avg_volt);
          chartState.Vnx_asw_chg_ext_cont++;
          if (chartState.Vnx_asw_chg_ext_cont == STT_CHG_TAIL_STEPS) {
            chartState.Vxx_asw_chg_tail_volt = chartState.Vxx_asw_chg_avg_volt;
          }

          if ((chartState.Vnx_asw_chg_ext_cont >= STT_CHG_FLAT_STEPS) &&
              (chartState.Vxx_asw_chg_avg_volt >= fminf
               (chartState.Vxx_asw_chg_mark_volt, chartState.Vxx_asw_chg_tail_volt) +
               STT_CHG_RISE_V)) {
            chartState.Vxx_asw_chg_mark_volt = chartState.Vxx_asw_chg_avg_volt;
            chartState.Vnx_asw_chg_ext_cont = 0U;
          }
        }

        if ((!rtVbx_asw_chem_lipo) && (!rtVbx_asw_current_based) &&
            (rtVxx_asw_filtered_voltage < chartState.Vxx_asw_ref_volt - STT_CHG_DROP_V)) {
          chartState.Vnx_asw_chg_fall_cont++;
        } else {
          chartState.Vnx_asw_chg_fall_cont = 0U;
        }

        if (!rtVbx_asw_chem_lipo) {
          exit_now = ((chartState.Vnx_asw_chg_ext_cont >= (rtVbx_asw_current_based ?
            STT_CUR_EXIT_STEPS : STT_CHG_FLAT_STEPS)) ||
                      (chartState.Vnx_asw_chg_fall_cont >= STT_CHG_DROP_STEPS));
        }

        if (exit_now) {
          chartState.Vnx_asw_discharge_det_cont = (int16_T)(rtVbx_asw_chem_lipo ? -LIPO_INHIBIT_STEPS : -STT_RELAX_STEPS);
          chartState.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          chartState.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
        if (chartState.Vnx_asw_config_confirm_tmr >= 30) {
          /* Outport: '<Root>/Vbx_asw_config_accept_flag' */
          rtVbx_asw_config_accept_flag = false;
          chartState.Vbx_asw_config_pending_flag = false;
          chartState.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          chartState.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
          chartState.Vnx_asw_config_confirm_tmr++;

          /* Outport: '<Root>/Vbx_asw_enable' */
          rtVbx_asw_enable = (chartState.Vnx_asw_config_confirm_tmr < 30);
        }
        break;

       case IN_DISCHARGE:
        if (rtVbx_asw_chem_lipo) {
          exit_now = ((chartState.Vnx_asw_discharge_ext_cont >= LIPO_DISCHARGE_EXIT_STEPS) ||
                      (rtVxx_asw_filtered_voltage_deri > LIPO_DIRECTION_V_PER_S));
          chartState.Vnx_asw_discharge_ext_cont = (uint16_T)(((!exit_now) &&
            (rtVxx_asw_filtered_voltage_deri > -LIPO_FLAT_V_PER_S)) ?
            (chartState.Vnx_asw_discharge_ext_cont + 1) : 0);
        } else if (rtVbx_asw_current_based) {
          chartState.Vnx_asw_discharge_ext_cont = (uint16_T)((rtVxx_bsw_batt_current >
            -STT_CUR_EXIT_A) ? (chartState.Vnx_asw_discharge_ext_cont + 1) : 0);
        } else {
        if (rtVxx_asw_filtered_voltage > chartState.Vxx_asw_ref_volt) {
          chartState.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
        }

        if (rtVxx_asw_filtered_voltage <= chartState.Vxx_asw_ref_volt -
            STT_DSG_FALL_V) {
          chartState.Vxx_asw_ref_volt = rtVxx_asw_filtered_voltage;
          chartState.Vxx_asw_dsg_low_volt = rtVxx_asw_filtered_voltage;
          chartState.Vxx_asw_dsg_low_sag = rtVxx_asw_load_sag;
          chartState.Vnx_asw_discharge_ext_cont = 0U;
        } else {
          chartState.Vnx_asw_discharge_ext_cont++;
        }

        still_loaded = ((chartState.Vxx_asw_dsg_low_sag >= STT_DSG_SAG_V) &&
                        (rtVxx_asw_filtered_voltage < chartState.Vxx_asw_dsg_low_volt +
                         STT_DSG_BACK * chartState.Vxx_asw_dsg_low_sag));
        }

        if (!rtVbx_asw_chem_lipo) {
          exit_now = ((chartState.Vnx_asw_discharge_ext_cont >= (rtVbx_asw_current_based ?
            STT_CUR_EXIT_STEPS : (still_loaded ?
            STT_DSG_LOAD_STEPS : STT_DSG_FLAT_STEPS))) ||
            ((!rtVbx_asw_current_based) && (!still_loaded) &&
             (chartState.Vnx_asw_discharge_ext_cont >= STT_DSG_RISE_STEPS) &&
             (rtVxx_asw_filtered_voltage >= chartState.Vxx_asw_dsg_low_volt +
              STT_DSG_RISE_V)));
        }

        if (exit_now) {
          chartState.Vnx__asw_chg_det_cont = (int16_T)(rtVbx_asw_chem_lipo ? -LIPO_INHIBIT_STEPS : -STT_REBOUND_STEPS);
          chartState.Vxx_asw_settle_slope = 0.0F;
          chartState.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          chartState.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
          chartState.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          chartState.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
          chartState.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' */
          rtVnx_asw_batt_stt = 0U;
          chartState.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
              rtVxx_asw_filtered_voltage_deri) > STT_WAKE_SLOPE)) {
          chartState.Vnx_asw_soc_sleep_ext = rtVnx_asw_soc_percent;
          chartState.Vnx_asw_quiet_cont = 0;
          chartState.is_SLEEP = IN_NO_ACTIVE_CHILD;
          chartState.is_c3_asw_batt_stt_machine_V002 = IN_STANDBY;

          /* Outport: '<Root>/Vnx_asw_batt_stt' incorporates:
           *  Inport: '<Root>/Vnx_asw_soc_percent'
           */
          rtVnx_asw_batt_stt = 0U;
          chartState.Vnx_asw_standby_tmr = Nnx_asw_tmr_sleep;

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
          if (chartState.Vnx_asw_sleep_timer_ticks <
              chartState.Vnx_asw_storage_target_ticks) {
            chartState.Vnx_asw_sleep_timer_ticks++;
          }

          if (chartState.is_SLEEP == IN_NORMAL_SLEEP) {
            if ((chartState.Vnx_asw_sleep_timer_ticks >=
                 chartState.Vnx_asw_storage_target_ticks) &&
                (chartState.Vnx_asw_storage_target_ticks > 0) &&
                (rtVxx_bsw_min_cell_volt > rtVxx_bsw_storage_mode_volt + 0.5F))
            {
              chartState.is_SLEEP = IN_STORAGE;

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
            chartState.Vnx_asw_sleep_timer_ticks =
              chartState.Vnx_asw_storage_target_ticks;
            chartState.is_SLEEP = IN_NORMAL_SLEEP;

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

/* IBIS BSW interface. Chart state and all chart inputs stay in this translation unit. */
void BatteryState_Init(void)
{
    asw_batt_stt_machine_V002_initialize();
}

uint8_t BatteryState_Get(void)
{
    return rtVnx_asw_batt_stt;
}

/*
 * Chart inputs. The generated code declares them extern (it expects the
 * integration to own them); they are defined here. Each is written by
 * BatteryState_Step below, by BmsChart_SetConfigRequest, or left at its
 * production value.
 */
boolean_T rtVbx_asw_ble_conn;            /* a central is connected (exits Sleep)           */
boolean_T rtVbx_bsw_act_bal_en;          /* active balancing request: none on this board   */
boolean_T rtVbx_bsw_app_config_request;  /* a submitted configuration waits for SW1        */
boolean_T rtVbx_bsw_ota_update;          /* OTA in progress: OTA not ported, always false  */
boolean_T rtVbx_bsw_pas_bal_en;          /* Standby levelling running (bms_core.c)         */
boolean_T rtVbx_bsw_shipping_mode_input; /* shipping mode request: not ported, false       */
uint16_T rtVnx_bsw_button_time;          /* SW1 held, whole seconds                        */
uint8_T rtVnx_bsw_storage_time_input;    /* storage timer input: 0 = storage disabled      */
real32_T rtVxx_bsw_max_cell_volt;        /* highest used cell, volts                       */
real32_T rtVxx_bsw_min_cell_volt;        /* lowest used cell, volts                        */
real32_T rtVxx_bsw_storage_mode_volt;    /* storage target, volts (5.0 = storage off)      */
boolean_T rtasw_batt_stt_machine_enable; /* run the chart this step                        */
real32_T rtVxx_bsw_batt_current;         /* pack current, A, + charging                    */

/* Set by the BLE task, read in the SWI (one byte each). */
static volatile bool bmsChart_autoConfirm; /* confirm a pending request in Standby, no SW1 */
static bool bmsChart_levelling;            /* Standby levelling runs   (core SWI only)      */
static bool bmsChart_awake;                /* a BMS fault: do not sleep (core SWI only)     */

#define BMS_CHART_STANDBY        (0u) /* rtVnx_asw_batt_stt: STANDBY                        */
#define BMS_CHART_CONFIRM_HOLD_S (3u) /* the chart's SW1 hold for Configuration confirmation */

/**
 * @brief Return true when the V002 state chart is inside its Sleep or Storage superstate.
 *
 * @return true if rtVnx_asw_batt_stt is 11 (NORMAL_SLEEP) or 12 (STORAGE).
 */
bool BmsChart_InSleep(void)
{
    /* Read single-byte atomic output published by asw_batt_stt_machine_V002_step(). */
    uint8_T state = rtVnx_asw_batt_stt; /* one-byte read of the chart output */

    /* Both states allow MCU standby between readings (2 s) while BLE is disconnected. */
    return (state == 11u) || (state == 12u); /* NORMAL_SLEEP or STORAGE */
}

/**
 * @brief Feed Standby passive levelling into the chart's pas_bal_en input.
 *
 * While true the chart cannot go from Standby to Sleep (its Standby -> Sleep guard needs
 * !pas_bal_en), so the board stays awake while bms_core.c bleeds cells in Standby.
 *
 * @param[in] active  True while levelling runs (core SWI context, same as BatteryState_Step).
 */
void BmsChart_SetPassiveBalancing(bool active)
{
    bmsChart_levelling = active;
    rtVbx_bsw_pas_bal_en = bmsChart_levelling || bmsChart_awake;
}

/** @brief A BMS fault holds the chart out of Sleep, by the same input (core SWI). */
void BmsChart_SetAwake(bool hold)
{
    bmsChart_awake = hold;
    rtVbx_bsw_pas_bal_en = bmsChart_levelling || bmsChart_awake;
}

/** @brief The readings had a gap: the pack may have been charged or loaded meanwhile. */
void BatteryState_ResetQuietTime(void)
{
    chartState.Vnx_asw_quiet_cont = 0;
}

/**
 * @brief Forward a pending configuration change into the V002 state chart.
 *
 * @param[in] request      True while a submitted configuration or threshold change waits (bms_telemetry.c).
 * @param[in] autoConfirm  True: confirm it for the chart in Standby without SW1 (see BatteryState_Step).
 */
void BmsChart_SetConfigRequest(bool request, bool autoConfirm)
{
    /* Atomic 1-byte writes consumed on the next BatteryState_Step() in SWI context. */
    bmsChart_autoConfirm = autoConfirm;
    rtVbx_bsw_app_config_request = request; /* latched by the chart, cleared on disconnect */
}

/**
 * @brief Feed cell min/max voltages, BLE link, and button hold into generated chart V002.
 *
 * @param[in] minMv          Lowest populated cell voltage in mV (computed by Battery_Process).
 * @param[in] maxMv          Highest populated cell voltage in mV (computed by Battery_Process).
 * @param[in] packCurrent_A  Instantaneous signed pack current, zero in voltage mode.
 * @param[in] connected      True if BLE central is active (from bms_core.c).
 * @param[in] buttonSeconds  Debounced SW1 hold duration in seconds (from bms_core.c).
 */
void BatteryState_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds, float packCurrent_A)
{
    /* The chart needs actual current, even when SOC bridged a gap. */
    rtVxx_bsw_batt_current = packCurrent_A;
    /* A change waits and the chart is in Standby: confirm it as a 3 s SW1 hold would, so
     * the chart enters Configuration confirmation (5), where the BLE task saves it. Only
     * in Standby, where SW1 time just restarts the Sleep timer; any other state ignores it
     * here and the change expires unsaved. */
    if ((bmsChart_autoConfirm == true) && (rtVbx_bsw_app_config_request == true) && (connected == true) &&
        (rtVnx_asw_batt_stt == BMS_CHART_STANDBY) && (buttonSeconds < BMS_CHART_CONFIRM_HOLD_S))
    {
        buttonSeconds = BMS_CHART_CONFIRM_HOLD_S;
    }

    /* Supply debounced SW1 seconds; >0 wakes chart from Sleep, >=3 confirms staged config. */
    rtVnx_bsw_button_time = buttonSeconds; /* chart leaves Sleep when > 0, confirms config at >= 3 */
    /* Inform chart of active BLE link so connected sessions never enter Sleep. */
    rtVbx_asw_ble_conn = connected; /* chart leaves Sleep on a connection                   */
    /* Convert millivolts to Volts for Simulink real32_T inputs. */
    rtVxx_bsw_min_cell_volt = minMv / 1000.0F; /* mV -> V, the chart's unit                            */
    rtVxx_bsw_max_cell_volt = maxMv / 1000.0F; /* mV -> V                                              */
    /* Park chart storage target at 5.0 V so external bms_core.c Storage SM owns bleed control. */
    rtVxx_bsw_storage_mode_volt = 5.0F; /* storage off: no cell ever exceeds 5.0 V + 0.5 V      */
    /* Keep enabled subsystem active on every valid AFE cell burst. */
    rtasw_batt_stt_machine_enable = true; /* enabled every step                                   */
    /* Step the MATLAB Stateflow state machine V002. */
    asw_batt_stt_machine_V002_step(); /* the generated chart step                             */
}

#if !BMS_CURRENT_SENSING
static float chargeFilterV;
static uint8_t chargeDropHold;
static bool sleepAnchor;
static float sleepAnchorV;

/*
 * Voltage-only direction guards around the V002 chart (the chart is not
 * modified; only its slope input is conditioned, awake cadence only).
 * Log bms-20261208-122725: at 28 A on the flat part of the curve the cell
 * slope was only ~-0.43 mV/s, so noise windows flatter than -0.1 mV/s for
 * 10 s (or one noisy rising sample) dropped Discharge to Standby, and the
 * chart cannot re-enter Discharge below -0.5 mV/s. When the load stopped,
 * the rebound (+1 mV/s, still +0.4 mV/s 30 s later) was taken as Charge.
 *   1. In Discharge: a rise must persist 2 s and a flat slope 15 s before the
 *      chart sees it (it then adds its own 10 s: ~25 s for a flat exit). A
 *      real stop rebounds strongly and still exits in ~2 s.
 *   2. For 60 s after Discharge ends, a rising slope is not passed on
 *      (rebound is not charging); a charger is recognised after that.
 *   3. For 25 s after Charge ends, a falling slope is not passed on
 *      (relaxation is not a load).
 *   4. In Charge (at or under the chart's 4.19 V CV limit): log
 *      bms-20261208-122725 charged on the plateau at ~0.03 mV/s, under the
 *      chart's 0.1 mV/s "flat" limit, so it dropped to Standby after 10 s
 *      with the charger still on and could not re-enter (+0.5 mV/s). A flat
 *      slope is held while the filtered voltage still rises 1 mV per minute;
 *      a minute without that rise passes the flat slope on (chart: +10 s).
 *      A fall of under 3 mV from the Charge peak (+-2 mV cell noise, or the
 *      pause clamp in Lipo_FilterVoltage letting go) is held up to 5 s;
 *      a charger removed drops far more and still exits at once. Above
 *      4.19 V the chart's own CV termination decides flat stretches.
 */

static uint8_t dsgRiseSteps;  /* consecutive rising readings while in Discharge   */
static uint8_t dsgFlatSteps;  /* consecutive flat readings while in Discharge     */
static uint16_t chgFlatSteps; /* flat readings in Charge since the last 1 mV rise */
static float chgAnchorV;      /* filtered voltage at the last rise in Charge      */
static float chgPeakV;        /* highest filtered voltage in this Charge          */
static uint8_t chgFallSteps;  /* consecutive held falling readings in Charge      */
static uint16_t reboundSteps; /* readings left in the post-discharge guard        */
static uint16_t relaxSteps;   /* readings left in the post-charge guard           */
/* The SOC model's own slope output. It publishes rtVxx_asw_filtered_voltage_deri
 * only on its 1 s sub-rate and the chart reads the held value in between, so the
 * guarded value is written just for the chart step and the model's value is put
 * back afterwards: the guard never reads its own output. */
static float modelSlope;

/**
 * @brief Restart the Charge guard at the present filtered voltage (outside Charge, or after a re-seed).
 */
static void Lipo_ResetChargeGuard(void)
{
    chgFlatSteps = 0u;
    chgFallSteps = 0u;
    chgAnchorV = rtVxx_asw_filtered_voltage;
    chgPeakV = rtVxx_asw_filtered_voltage;
}

/**
 * @brief Charge guard (item 4 above): hold slow plateau charging and small dips in Charge.
 *
 * - A falling slope (the chart's immediate exit) is held while the filtered voltage is less
 *   than 3 mV under its Charge peak, for at most 5 s: noise, or a released pause clamp.
 *   A charger removed drops the voltage by far more and still exits at once.
 * - A flat slope is held while the filtered voltage still rises 1 mV per 60 s; after a
 *   minute without that rise the chart sees at most a flat slope (it then exits in 10 s,
 *   even through noise); a later 1 mV rise restarts the hold.
 * - Above 4.19 V the chart's own CV termination decides flat stretches.
 *
 * @param[in] slope  The model's slope for this step, V/s.
 *
 * @return The slope the chart sees this step.
 */
static float Lipo_GuardCharge(float slope)
{
    float v = rtVxx_asw_filtered_voltage;
    float out = slope;

    chgPeakV = (v > chgPeakV) ? v : chgPeakV;

    if (slope < -LIPO_DIRECTION_V_PER_S) /* the chart would leave at once */
    {
        if (((chgPeakV - v) < LIPO_CHG_DIP_V) && (chgFallSteps < LIPO_CHG_FALL_STEPS))
        {
            chgFallSteps++;
            out = LIPO_CHG_HOLD_SLOPE;
        }

        return out;
    }

    chgFallSteps = 0u;

    if ((v >= (chgAnchorV + LIPO_CHG_RISE_V)) || (v > LIPO_CHG_CV_V))
    {
        chgFlatSteps = 0u; /* 1 mV up within the window, or in CV: the chart decides */
        chgAnchorV = v;
    }
    else if (chgFlatSteps < LIPO_CHG_FLAT_STEPS)
    {
        chgFlatSteps++; /* no 1 mV rise yet: hold while the window runs */
        out = (slope < LIPO_CHG_HOLD_SLOPE) ? LIPO_CHG_HOLD_SLOPE : slope;
    }
    else
    {
        /* A minute with no 1 mV rise: not charging. A noisy positive slope would keep
         * resetting the chart's 10 s flat counter, so it sees at most a flat slope. */
        out = (slope > 0.0F) ? 0.0F : slope;
    }

    return out;
}

/**
 * @brief Condition the chart's slope input against flat-discharge drop-outs and rebound/relaxation (see above).
 *
 * SWI context only, like all model state here. Awake cadence only: Sleep keeps its own wake logic.
 *
 * @param[in] periodTicks  Reading cadence (10 awake).
 * @param[in] reseeded       True after a gap or rate switch: all guards restart.
 *
 * @return true if the chart input was replaced (the caller restores modelSlope after the chart step).
 */
static bool Lipo_GuardSlope(uint32_t periodTicks, bool reseeded)
{
    float slope = modelSlope;

    if ((reseeded == true) || (periodTicks >= BATTERY_SLOW_PERIOD_TICKS))
    {
        dsgRiseSteps = 0u;
        dsgFlatSteps = 0u;
        reboundSteps = 0u;
        relaxSteps = 0u;
        Lipo_ResetChargeGuard();

        return false; /* Sleep cadence keeps its own wake logic; a re-seed starts flat */
    }

    if (rtVnx_asw_batt_stt == 3u) /* CHARGE */
    {
        slope = Lipo_GuardCharge(slope);
    }
    else
    {
        Lipo_ResetChargeGuard(); /* Charge starts from the voltage it enters at */
    }

    if (rtVnx_asw_batt_stt == 2u) /* DISCHARGE */
    {
        if (slope > LIPO_DIRECTION_V_PER_S) /* the chart would leave at once */
        {
            dsgFlatSteps = 0u;
            if (dsgRiseSteps < LIPO_DSG_RISE_STEPS)
            {
                dsgRiseSteps++;
                slope = LIPO_DSG_HOLD_SLOPE;
            }
        }
        else if (slope > -LIPO_FLAT_V_PER_S) /* the chart's exit counter would count */
        {
            dsgRiseSteps = 0u;
            if (dsgFlatSteps < LIPO_DSG_FLAT_STEPS)
            {
                dsgFlatSteps++;
                slope = LIPO_DSG_HOLD_SLOPE;
            }
        }
        else /* clearly falling: discharge confirmed */
        {
            dsgRiseSteps = 0u;
            dsgFlatSteps = 0u;
        }
    }
    else
    {
        dsgRiseSteps = 0u;
        dsgFlatSteps = 0u;

        if (rtVnx_asw_batt_stt == 0u) /* STANDBY: the guards after a load or a charge */
        {
            if ((reboundSteps > 0u) && (slope > 0.0F))
            {
                slope = 0.0F; /* rebound after a load is not charging */
            }

            if ((relaxSteps > 0u) && (slope < 0.0F))
            {
                slope = 0.0F; /* relaxation after a charge is not a load */
            }
        }
    }

    if (reboundSteps > 0u)
    {
        reboundSteps--;
    }

    if (relaxSteps > 0u)
    {
        relaxSteps--;
    }

    rtVxx_asw_filtered_voltage_deri = slope; /* this chart step only */

    return true;
}

/* FilterCellMean already rejected torn bursts and computed the median.
 * LiPo adds only the charge pause hold and its special Sleep wake rule. */
static float Lipo_HoldChargingVoltage(float filtered, float meanV, uint32_t periodTicks, bool reseeded)
{
    if (reseeded)
    {
        chargeDropHold = 0u;
        chargeFilterV = meanV;
        sleepAnchor = false;
    }
    if (periodTicks < BATTERY_SLOW_PERIOD_TICKS)
    {
        if (rtVnx_asw_batt_stt == 3u)
        {
            /* While charging, ride through transient SkyRC PWM/balance pauses up to 5.0 s
             * so torn-scan dips > 0.3 mV never trip V002's zero-debounce -0.5 mV/s cutoff. */
            if ((filtered < (chargeFilterV - LIPO_CHG_DROP_V)) && (chargeDropHold < LIPO_CHG_HOLD_STEPS))
            {
                chargeDropHold++;
                filtered = chargeFilterV;
            }
            else
            {
                chargeDropHold = 0u;
                chargeFilterV = filtered;
            }
        }
        else
        {
            chargeDropHold = 0u;
            chargeFilterV = filtered;
        }

        return filtered;
    }

    /* Low-power Sleep mode: bypass 3-sample median lag and wake immediately on >= 10 mV shift
     * instead of waiting up to 10 slow polls for V003's TID[1] derivative timer. */
    chargeDropHold = 0u;
    chargeFilterV = meanV;

    if (sleepAnchor == false)
    {
        sleepAnchorV = meanV;
        sleepAnchor = true;
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    else if (((rtVnx_asw_batt_stt == 11u) || (rtVnx_asw_batt_stt == 12u)) &&
             (fabsf(meanV - sleepAnchorV) >= LIPO_SLEEP_WAKE_STEPV))
    {
        rtVxx_asw_filtered_voltage_deri = meanV - sleepAnchorV;
    }
    else
    {
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }

    return meanV;
}

float BatteryState_LiPoStep(const CellScan *scan, float filteredMean_V, const BatteryInput *input, bool restart)
{
    const uint8_t previous = rtVnx_asw_batt_stt;
    const uint32_t periodTicks = input->periodTicks;
    if (restart)
    {
        modelSlope = 0.0F;
    }
    const float filtered = Lipo_HoldChargingVoltage(filteredMean_V, scan->meanV, periodTicks, restart);
    const bool guarded = Lipo_GuardSlope(periodTicks, restart);
    BatteryState_Step(scan->minMv, scan->maxMv, input->bleConnected, input->buttonHeld_s, 0.0F);
    if (guarded == true)
    {
        rtVxx_asw_filtered_voltage_deri = modelSlope; /* the model's value again, as it published it */
    }

    if ((previous == 3u) && (rtVnx_asw_batt_stt == 0u))
    {
        relaxSteps = (periodTicks < BATTERY_SLOW_PERIOD_TICKS) ? LIPO_CHG_RELAX_STEPS : 0u; /* relaxation guard */
    }
    if ((previous == 2u) && (rtVnx_asw_batt_stt == 0u))
    {
        reboundSteps = (periodTicks < BATTERY_SLOW_PERIOD_TICKS) ? LIPO_DSG_REBOUND_STEPS : 0u; /* rebound guard */
    }

    return filtered;
}

void BatteryState_LiPoAfterSoc(uint32_t periodTicks)
{
    if (periodTicks >= BATTERY_SLOW_PERIOD_TICKS)
    {
        /* Keep the 1 s difference from kicking the chart out of Sleep (> 0.5 mV). */
        rtVxx_asw_filtered_voltage_deri = 0.0F;
    }
    modelSlope = rtVxx_asw_filtered_voltage_deri; /* its slope (new on its 1 s rate) */
}

#endif
