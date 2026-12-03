/**
 * @file  bms_chart.c
 * @brief Wrapper around the generated battery state chart (asw_batt_stt_machine_V002).
 *
 * The generated chart is compiled exactly as received from MATLAB: this file
 * includes its .c and only supplies its inputs, steps it, and reads its
 * outputs. Nothing generated is edited (user rule).
 */
#include <stdbool.h> /* bool for the wrapper API                                  */
#include <stdint.h>  /* fixed-width types used by the wrapper API                 */

/* Both generated models (chart and SOC estimator) export the same private
 * state names (rtDW_l, rtM_j, ...). These defines rename the chart's copies
 * to *_stt inside this translation unit only, so the two models link side by
 * side without editing either generated file. */
#define rtDW_l     rtDW_stt                                  /* chart block states                     */
#define rtM_j      rtM_stt                                   /* chart real-time model object           */
#define DW_l5      DW_stt_t                                  /* chart block-state type                 */
#define RT_MODEL_d RT_MODEL_stt_t                            /* chart real-time model type             */
#define tag_RTM_j  tag_RTM_stt                               /* chart real-time model struct tag       */
#include "../generated/stt_v002/asw_batt_stt_machine_V002.c" /* the chart, unmodified */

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
boolean_T rtVbx_bsw_pas_bal_en;          /* passive balancing request: always disabled     */
boolean_T rtVbx_bsw_shipping_mode_input; /* shipping mode request: not ported, false       */
uint16_T rtVnx_bsw_button_time;          /* SW1 held, whole seconds                        */
uint8_T rtVnx_bsw_storage_time_input;    /* storage timer input: 0 = storage disabled      */
real32_T rtVxx_bsw_max_cell_volt;        /* highest used cell, volts                       */
real32_T rtVxx_bsw_min_cell_volt;        /* lowest used cell, volts                        */
real32_T rtVxx_bsw_storage_mode_volt;    /* storage target, volts (5.0 = storage off)      */
boolean_T rtasw_batt_stt_machine_enable; /* run the chart this step                        */

/*
 * True while the chart is in Sleep. Reads the generated chart's output only:
 * battery state 11 = NORMAL_SLEEP and 12 = STORAGE are both inside its SLEEP
 * superstate (see the IN_SLEEP case in the generated .c).
 */
bool BmsChart_InSleep(void)
{
    uint8_T state = rtVnx_asw_batt_stt; /* one-byte read of the chart output */

    return (state == 11u) || (state == 12u); /* NORMAL_SLEEP or STORAGE */
}

/*
 * Chart input "app configuration request": true while a submitted
 * configuration waits for its SW1 hold (bms_config.c). Written by the BLE task,
 * read by the chart step in the BMS software interrupt; a single byte, so the
 * write is atomic.
 */
void BmsChart_SetConfigRequest(bool request)
{
    rtVbx_bsw_app_config_request = request; /* latched by the chart, cleared on disconnect */
}

/*
 * One chart step, called once per completed AFE reading (100 ms awake, 5 s in
 * low power) from BmsModels_Step. Sets the inputs, then runs the generated step.
 */
void BmsChart_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds)
{
    rtVnx_bsw_button_time = buttonSeconds;     /* chart leaves Sleep when > 0, confirms config at >= 3 */
    rtVbx_asw_ble_conn = connected;            /* chart leaves Sleep on a connection                   */
    rtVxx_bsw_min_cell_volt = minMv / 1000.0F; /* mV -> V, the chart's unit                            */
    rtVxx_bsw_max_cell_volt = maxMv / 1000.0F; /* mV -> V                                              */
    rtVxx_bsw_storage_mode_volt = 5.0F;        /* storage off: no cell ever exceeds 5.0 V + 0.5 V      */
    rtasw_batt_stt_machine_enable = true;      /* enabled every step                                   */
    asw_batt_stt_machine_V002_step();          /* the generated chart step                             */
}
