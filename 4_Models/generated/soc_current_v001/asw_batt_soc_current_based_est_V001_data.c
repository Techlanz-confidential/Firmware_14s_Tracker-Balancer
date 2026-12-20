/*
 * File: asw_batt_soc_current_based_est_V001_data.c
 *
 * Code generated for Simulink model 'asw_batt_soc_current_based_est_V001'.
 *
 * Replaced legacy 111-point / 71-point tables with the production 21-point OCV curve
 * (active runtime lookup runs via BmsOcv_Percent() in 4_Models/bms/bms_ocv.c).
 */

#include "asw_batt_soc_current_based_est_V001.h"

/* Constant parameters (21-point 5%-step LiPo default) */
const ConstP_df rtConstP = {
  /* SOC (%) — 21 points (0%..100% in 5% steps) */
  { 0.0F, 5.0F, 10.0F, 15.0F, 20.0F, 25.0F, 30.0F, 35.0F, 40.0F, 45.0F, 50.0F,
    55.0F, 60.0F, 65.0F, 70.0F, 75.0F, 80.0F, 85.0F, 90.0F, 95.0F, 100.0F },

  /* Cell voltage (V) — 21 points (3.00 V..4.20 V LiPo default) */
  { 3.00F, 3.17F, 3.22F, 3.28F, 3.34F, 3.40F, 3.45F, 3.49F, 3.53F, 3.57F, 3.61F,
    3.65F, 3.69F, 3.73F, 3.77F, 3.81F, 3.85F, 3.90F, 3.97F, 4.05F, 4.20F }
};
