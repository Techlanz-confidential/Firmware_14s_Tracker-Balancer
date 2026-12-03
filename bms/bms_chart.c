#include <stdbool.h>
#include <stdint.h>
/* Both models export the same generated private state names. Scope the chart's
 * names in this translation unit, preserving the files received from MATLAB. */
#define rtDW_l     rtDW_stt
#define rtM_j      rtM_stt
#define DW_l5      DW_stt_t
#define RT_MODEL_d RT_MODEL_stt_t
#define tag_RTM_j  tag_RTM_stt
#include "../generated/stt_v002/asw_batt_stt_machine_V002.c"

boolean_T rtVbx_asw_ble_conn;
boolean_T rtVbx_bsw_act_bal_en;
boolean_T rtVbx_bsw_app_config_request;
boolean_T rtVbx_bsw_ota_update;
boolean_T rtVbx_bsw_pas_bal_en;
boolean_T rtVbx_bsw_shipping_mode_input;
uint16_T rtVnx_bsw_button_time;
uint8_T rtVnx_bsw_storage_time_input;
real32_T rtVxx_bsw_max_cell_volt;
real32_T rtVxx_bsw_min_cell_volt;
real32_T rtVxx_bsw_storage_mode_volt;
boolean_T rtasw_batt_stt_machine_enable;

/* Wrapper around the generated chart (asw_batt_stt_machine_V002, unmodified):
 * battery state 11 = Sleep (NORMAL_SLEEP), 12 = Storage, both inside SLEEP. */
bool BmsChart_InSleep(void)
{
    uint8_T state = rtVnx_asw_batt_stt;

    return (state == 11u) || (state == 12u);
}

/* Written by the BLE task, read by the chart step (one byte). */
void BmsChart_SetConfigRequest(bool request)
{
    rtVbx_bsw_app_config_request = request;
}

void BmsChart_Step(uint16_t minMv, uint16_t maxMv, bool connected, uint16_t buttonSeconds)
{
    rtVnx_bsw_button_time = buttonSeconds;
    rtVbx_asw_ble_conn = connected;
    rtVxx_bsw_min_cell_volt = minMv / 1000.0F;
    rtVxx_bsw_max_cell_volt = maxMv / 1000.0F;
    rtVxx_bsw_storage_mode_volt = 5.0F; /* production storage-off input */
    rtasw_batt_stt_machine_enable = true;
    asw_batt_stt_machine_V002_step();
}
