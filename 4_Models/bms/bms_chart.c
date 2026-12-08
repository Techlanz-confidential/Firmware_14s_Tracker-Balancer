/**
 * @file  bms_chart.c
 * @brief Isolation wrapper around Simulink-generated current-based state machine (V001).
 *
 * Renames the colliding ERT global symbols (`rtDW_l`, `rtM_j`, `DW_l5`,
 * `RT_MODEL_d`, `tag_RTM_j`) so `asw_batt_stt_machine_current_based_V001` links
 * alongside `asw_batt_soc_current_based_est_V001` without modifying generated files.
 */
#include "bms_models.h"

#include <stdbool.h> /* bool for the wrapper API */

/*
 * Both ERT models export identically named globals (rtDW_l, rtM_j, DW_l5).
 * Redirect the state chart's symbols to private names before including it.
 */
#define rtDW_l     rtDW_stt
#define rtM_j      rtM_stt
#define DW_l5      DW_stt_t
#define RT_MODEL_d RT_MODEL_stt_t
#define tag_RTM_j  tag_RTM_stt

/* Include the generated state machine directly into this translation unit. */
#include "../generated/stt_current_v001/asw_batt_stt_machine_current_based_V001.c"

/*
 * Chart input storage owned by this wrapper. `rtVxx_bsw_batt_current` and
 * `rtVnx_asw_soc_percent` are shared directly with bms_models.c and the SOC model.
 */
boolean_T rtVbx_asw_ble_conn;            /**< True while a BLE central is connected (exits Sleep).     */
boolean_T rtVbx_bsw_act_bal_en;          /**< External active-balancing active flag (unused by chart).  */
boolean_T rtVbx_bsw_app_config_request;  /**< A submitted change waits for Configuration confirmation. */
boolean_T rtVbx_bsw_ota_update;          /**< OTA update flag (not active on this image).              */
boolean_T rtVbx_bsw_pas_bal_en;          /**< Standby levelling running (bms_core.c): holds Standby.   */
boolean_T rtVbx_bsw_shipping_mode_input; /**< Shipping mode input (unused).                            */
uint16_T rtVnx_bsw_button_time;          /**< Debounced SW1 hold time in whole seconds.                */
uint8_T rtVnx_bsw_storage_time_input;    /**< Chart storage timer input (0 = managed by core layer).   */
real32_T rtVxx_bsw_max_cell_volt;        /**< Highest valid pack cell voltage in volts.                */
real32_T rtVxx_bsw_min_cell_volt;        /**< Lowest valid pack cell voltage in volts.                 */
real32_T rtVxx_bsw_storage_mode_volt;    /**< Storage target cell voltage in volts.                    */
boolean_T rtasw_batt_stt_machine_enable; /**< Enable port driving the 100 ms state chart step.         */

/* Set by the BLE task, read in the SWI (one byte each). */
static volatile bool bmsChart_autoConfirm; /* confirm a pending request in Standby, no SW1 */

#define BMS_CHART_STANDBY        (0u) /* rtVnx_asw_batt_stt: STANDBY                        */
#define BMS_CHART_CONFIRM_HOLD_S (3u) /* the chart's SW1 hold for Configuration confirmation */

/**
 * @brief Query whether the current-based state chart is currently in Sleep (11) or Storage (12).
 *
 * @return true if battery state is 11 or 12; false otherwise.
 */
bool BmsChart_InSleep(void)
{
    /* Read the 1-byte chart output state cleanly. */
    uint8_T state = rtVnx_asw_batt_stt;

    return (state == 11u) || (state == 12u);
}

/**
 * @brief Feed Standby passive levelling into the chart's pas_bal_en input.
 *
 * While true the chart cannot go from Standby to Sleep (its Standby -> Sleep guard needs
 * !pas_bal_en), so the board stays awake while bms_core.c bleeds cells in Standby.
 *
 * @param[in] active  True while levelling runs (core SWI context, same as BmsChart_Step).
 */
void BmsChart_SetPassiveBalancing(bool active)
{
    rtVbx_bsw_pas_bal_en = active ? true : false; /* one-byte write */
}

/**
 * @brief Forward a pending configuration change into the state chart.
 *
 * @param[in] request      True while a submitted configuration or threshold change waits (bms_telemetry.c).
 * @param[in] autoConfirm  True: confirm it for the chart in Standby without SW1 (see BmsChart_Step).
 */
void BmsChart_SetConfigRequest(bool request, bool autoConfirm)
{
    /* Atomic 1-byte writes consumed on the next BmsChart_Step() in SWI context. */
    bmsChart_autoConfirm = autoConfirm;
    rtVbx_bsw_app_config_request = request; /* latched by the chart, cleared on disconnect */
}

/**
 * @brief Drive all chart inputs and execute one step of State_Machine/V001.
 *
 * @param[in] minMv          Lowest valid cell voltage in millivolts.
 * @param[in] maxMv          Highest valid cell voltage in millivolts.
 * @param[in] currentA       Signed pack current in amperes (+ charging, - discharging).
 * @param[in] connected      true if a BLE central is currently connected.
 * @param[in] buttonSeconds  Debounced SW1 hold duration in whole seconds.
 */
void BmsChart_Step(uint16_t minMv, uint16_t maxMv, float currentA, bool connected, uint16_t buttonSeconds)
{
    /* A change waits and the chart is in Standby: confirm it as a 3 s SW1 hold would, so
     * the chart enters Configuration confirmation (5), where the BLE task saves it. Only
     * in Standby, where SW1 time just restarts the Sleep timer; any other state ignores it
     * here and the change expires unsaved. */
    if ((bmsChart_autoConfirm == true) && (rtVbx_bsw_app_config_request == true) && (connected == true) &&
        (rtVnx_asw_batt_stt == BMS_CHART_STANDBY) && (buttonSeconds < BMS_CHART_CONFIRM_HOLD_S))
    {
        buttonSeconds = BMS_CHART_CONFIRM_HOLD_S;
    }

    /* Populate voltage, current, connectivity, and button inputs in physical units. */
    rtVxx_bsw_min_cell_volt      = (real32_T)minMv / 1000.0F;
    rtVxx_bsw_max_cell_volt      = (real32_T)maxMv / 1000.0F;
    rtVxx_bsw_batt_current       = (real32_T)currentA;
    rtVbx_asw_ble_conn           = connected ? true : false;
    rtVnx_bsw_button_time        = buttonSeconds;
    rtVbx_bsw_act_bal_en         = false;
    rtVxx_bsw_storage_mode_volt  = 3.5F;
    rtVnx_bsw_storage_time_input = 0u;
    rtasw_batt_stt_machine_enable = true;

    /* Advance the generated Simulink state chart by one step. */
    asw_batt_stt_machine_current_based_V001_step();
}
