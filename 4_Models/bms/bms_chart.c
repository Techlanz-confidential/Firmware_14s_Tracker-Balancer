/**
 * @file  bms_chart.c
 * @brief Wrapper around the generated battery state chart (asw_batt_stt_machine_V002).
 *
 * This file includes the chart's .c, supplies its inputs, steps it, and reads its
 * outputs. Detection thresholds live in the generated file (its HAND EDITS block),
 * never here.
 *
 *                     current or slope: charging                current or slope: a load
 *        CHARGE (3) <----------------------------- STANDBY (0) -----------------------------> DISCHARGE (2)
 *             |  ended                              ^  |  ^  |                          ended      |
 *             +-------------------------------------+  |  |  +---------------------------<---------+
 *                                                      |  |
 *          a change waits and SW1 for 3 s (or auto)    |  |  SW1, a phone, or a load
 *        CONFIGURATION (5) <---------------------------+  +---------- SLEEP (11) <-- 120 s idle, no phone,
 *                                                                                    no balancing, no fault
 *
 *   The limits are in the generated file, block HAND EDITS. The chart's own Storage state (12) is not used:
 *   its target is parked at 5.0 V, and bms_core.c runs Storage.
 */
#include <stdbool.h> /* bool for the wrapper API                                  */
#include <stdint.h>  /* fixed-width types used by the wrapper API                 */
#include "1_Init/bms_build_config.h"

/* The build decides what the chart detects by, so these inputs are constants and the compiler drops the
 * other branches. The current build has no voltage model: its slope inputs are 0, its SOC is the coulomb
 * counter's. In the voltage build bms_models.c and soc_v003 own them. */
#define rtVbx_asw_current_based ((boolean_T)BMS_CURRENT_SENSING)
#if BMS_CURRENT_SENSING
#define rtVbx_asw_chem_lipo             ((boolean_T)0)
#define rtVxx_asw_filtered_voltage      (0.0F)
#define rtVxx_asw_filtered_voltage_deri (0.0F)
#define rtVxx_asw_load_sag              (0.0F)
#define rtVnx_asw_soc_percent           rtVnx_soccur_percent
#endif

/* Both generated models (chart and SOC estimator) export the same private
 * state names (rtDW_l, rtM_j, ...). These defines rename the chart's copies
 * to *_stt inside this translation unit only, so the two models link side by
 * side without editing either generated file. */
#define rtDW_l     rtDW_stt                                  /* chart block states                     */
#define rtM_j      rtM_stt                                   /* chart real-time model object           */
#define DW_l5      DW_stt_t                                  /* chart block-state type                 */
#define RT_MODEL_d RT_MODEL_stt_t                            /* chart real-time model type             */
#define tag_RTM_j  tag_RTM_stt                               /* chart real-time model struct tag       */
#include "../generated/stt_v002/asw_batt_stt_machine_V002.c" /* the chart */

/*
 * Chart inputs. The generated code declares them extern (it expects the
 * integration to own them); they are defined here. Each is written by
 * BmsChart_Step below, by BmsChart_SetConfigRequest, or left at its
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
 * @param[in] active  True while levelling runs (core SWI context, same as BmsChart_Step).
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
void BmsChart_Gap(void)
{
    rtDW_l.Vnx_asw_quiet_cont = 0;
}

/**
 * @brief Forward a pending configuration change into the V002 state chart.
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
 * @brief Feed cell min/max voltages, BLE link, and button hold into generated chart V002.
 *
 * @param[in] minMv          Lowest populated cell voltage in mV (computed by BmsModels_Step).
 * @param[in] maxMv          Highest populated cell voltage in mV (computed by BmsModels_Step).
 * @param[in] connected      True if BLE central is active (from bms_core.c).
 * @param[in] buttonSeconds  Debounced SW1 hold duration in seconds (from bms_core.c).
 */
void BmsChart_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds)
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
