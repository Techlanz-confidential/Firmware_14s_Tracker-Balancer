/**
 * @file  bms_soc_display.c
 * @brief SOC display over UART (see bms_soc_display.h). BLE task only.
 */
#include "bms_soc_display.h"

#if (BMS_SOC_DISPLAY_UART == 1)

#include <stddef.h>
#include <string.h>

#include <ti/drivers/GPIO.h>
#include <ti/drivers/UART2.h>
#include "ti_drivers_config.h"

#include "bms_core.h"
#include "bms_version.h"
#include "indicator/protocol_build.h"

#if !defined(CONFIG_UART2_SOC) || !defined(CONFIG_GPIO_UART2_SOC_TX)
#error "BMS_SOC_DISPLAY_UART needs a SysConfig UART2 named CONFIG_UART2_SOC, TX only on DIO20"
#endif

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

typedef enum
{
    SOCD_OFF = 0,  /* REG2 not commanded on: UART closed, DIO20 high impedance */
    SOCD_BOOTING,  /* REG2 on, STM8 starting                                   */
    SOCD_READY     /* sending on presses                                        */
} SocD_State;

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsAfe_Reading socd_reading;
static uint8_t socd_msg[PROTOCOL_MAX_LENGTH];
static uint8_t socd_msgLen;
static UART2_Handle socd_uart;
static SocD_State socd_state;
static uint32_t socd_since;
static uint32_t socd_pressBase;
static uint32_t socd_lastPress;
static uint32_t socd_lastLoad;
static uint32_t socd_lastSent;
static bool socd_sentOnce;
static bool socd_counting;
static bool socd_repeat;
static uint8_t socd_counter;
static uint32_t socd_sent;
static uint32_t socd_failed;

/*============================================================================*/
/*                                  UART                                      */
/*============================================================================*/

static void SocD_ParkPin(void)
{
    /* No direction: output driver and input buffer off, no pull. */
    GPIO_setConfig(CONFIG_GPIO_UART2_SOC_TX, GPIO_CFG_NO_DIR);
}

static void SocD_Close(void)
{
    if (socd_uart != NULL)
    {
        UART2_close(socd_uart); /* returns DIO20 to its SysConfig GPIO setting */
        socd_uart = NULL;
    }
    SocD_ParkPin();
}

static bool SocD_Open(void)
{
    UART2_Params params;

    if (socd_uart != NULL)
    {
        return true;
    }

    UART2_Params_init(&params);
    params.baudRate = BMS_SOCD_BAUD;
    /* 8N2: the spare stop bit gives the STM8's software UART (8N1) time to
     * store each byte of a long LOAD. */
    params.stopBits = UART2_StopBits_2;
    params.writeMode = UART2_Mode_NONBLOCKING; /* copies into the TX ring and returns */
    params.readMode = UART2_Mode_NONBLOCKING;
    socd_uart = UART2_open(CONFIG_UART2_SOC, &params);

    if (socd_uart == NULL)
    {
        SocD_ParkPin();
        return false;
    }

    return true;
}

/*============================================================================*/
/*                                 MESSAGES                                   */
/*============================================================================*/

static uint16_t SocD_Cv(int32_t mv)
{
    int32_t cv = (mv + 5) / 10;

    return ((cv < 0) || (cv >= 0xFFFF)) ? 0xFFFFu : (uint16_t)cv;
}

static int8_t SocD_DegC(int16_t dc)
{
    int32_t whole = (dc >= 0) ? (((int32_t)dc + 5) / 10) : (((int32_t)dc - 5) / 10);

    return (int8_t)((whole > 127) ? 127 : ((whole < -127) ? -127 : whole));
}

/* LOAD from the latest reading; 0 if there is none or the cell count is not
 * one the indicator accepts (6, 12, 14, 18). */
static uint8_t SocD_BuildLoad(bool haveReading, bool connected, uint8_t counter)
{
    protocol_load_t load;
    const BmsAfe_Reading *r = &socd_reading;
    uint8_t channel;
    uint8_t cell = 0u;
    int16_t minMv = INT16_MAX;
    int16_t maxMv = INT16_MIN;
    int16_t minDc = INT16_MAX;
    int16_t maxDc = INT16_MIN;

    if (haveReading == false)
    {
        return 0u;
    }

    (void)memset(&load, 0, sizeof(load));

    for (channel = 0u; (channel < BMS_AFE_CHANNELS) && (cell < PROTOCOL_MAX_CELLS); channel++)
    {
        if ((r->cellMap & (1u << channel)) != 0u)
        {
            int16_t mv = r->channelMv[channel];
            load.cell_voltage_cv[cell] = SocD_Cv(mv);
            minMv = (mv < minMv) ? mv : minMv;
            maxMv = (mv > maxMv) ? mv : maxMv;
            cell++;
        }
    }

    load.cell_count = cell;
    load.soc_percent = ((r->model.ready != 0u) && (r->model.socPercent <= 100u)) ? r->model.socPercent : 0u;
    load.soh_percent = 100u;                    /* no SOH estimate */
    load.cycle_count = 0u;                      /* no cycle counter on this board yet */
    load.pack_voltage_cv = SocD_Cv((int32_t)((r->stackMv > 0x7FFFFFFFu) ? 0x7FFFFFFFu : r->stackMv));
    load.imbalance_cv = (cell != 0u) ? SocD_Cv((int32_t)maxMv - minMv) : 0xFFFFu;
    load.temp_max_c = (int8_t)-128;
    load.temp_min_c = (int8_t)-128;

    if (r->ntcMeasured == true)
    {
        for (channel = 0u; channel < (uint8_t)(sizeof(r->ntcDc) / sizeof(r->ntcDc[0])); channel++)
        {
            if (channel != 1u) /* TS2 disabled, as telemetry 0xAA */
            {
                minDc = (r->ntcDc[channel] < minDc) ? r->ntcDc[channel] : minDc;
                maxDc = (r->ntcDc[channel] > maxDc) ? r->ntcDc[channel] : maxDc;
            }
        }
        load.temp_min_c = SocD_DegC(minDc);
        load.temp_max_c = SocD_DegC(maxDc);
    }

    load.charging = (r->model.batteryState == 3u) ? 1u : 0u; /* chart CHARGE */
    load.ble_connected = (connected == true) ? 1u : 0u;
    load.time_to_full_min = 0xFFFFu;
    load.sw_version_major = (uint8_t)BMS_FW_VERSION_MAJOR;
    load.sw_version_minor = (uint8_t)BMS_FW_VERSION_MINOR;

    return protocol_build_load(&load, counter, socd_msg);
}

static void SocD_Send(uint32_t nowMs)
{
    size_t written = 0u;
    bool quiet = (socd_sentOnce == true) && ((uint32_t)(nowMs - socd_lastSent) >= BMS_SOCD_QUIET_MS);

    if ((socd_msgLen == 0u) || (SocD_Open() == false))
    {
        socd_failed++;
        return;
    }

    (void)UART2_write(socd_uart, socd_msg, socd_msgLen, &written);

    if (written != (size_t)socd_msgLen)
    {
        socd_failed++;
        return;
    }

    socd_sent++;
    socd_sentOnce = true;
    socd_lastSent = nowMs;
    socd_repeat = quiet; /* the wake-up copy may have been lost */
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

void BmsSocDisplay_Start(void)
{
    SocD_ParkPin();
    socd_state = SOCD_OFF;
    socd_pressBase = BmsCore_ButtonPresses();
}

void BmsSocDisplay_Service(bool connected, uint32_t nowMs)
{
    bool have = BmsCore_GetReading(&socd_reading);
    bool powered = (have == true) && (socd_reading.reg2Live == (uint8_t)BMS_AFE_REG2_LIVE_ON);
    uint32_t presses = BmsCore_ButtonPresses();
    uint32_t newPresses;

    switch (socd_state)
    {
        case SOCD_OFF:
            socd_pressBase = presses; /* presses without display power are not kept */
            if (powered == true)
            {
                socd_state = SOCD_BOOTING;
                socd_since = nowMs;
            }
            break;

        case SOCD_BOOTING:
            if (powered == false)
            {
                socd_state = SOCD_OFF;
                SocD_Close();
            }
            else if ((uint32_t)(nowMs - socd_since) >= BMS_SOCD_BOOT_MS)
            {
                socd_state = SOCD_READY;
                socd_counting = false;
                socd_sentOnce = false;
                socd_repeat = false;
            }
            else
            {
                /* still starting; presses now are shown once ready */
            }
            break;

        case SOCD_READY:
        default:
            if (powered == false)
            {
                socd_state = SOCD_OFF;
                SocD_Close();
                break;
            }

            if (socd_repeat == true)
            {
                socd_repeat = false;
                SocD_Send(nowMs); /* just sent: not quiet, so no third copy */
                break;
            }

            newPresses = presses - socd_pressBase;
            socd_pressBase = presses;

            if (newPresses != 0u)
            {
                /* First press shows screen 0; every further press, one more. */
                socd_counter = (socd_counting == false) ? (uint8_t)(newPresses - 1u)
                                                        : (uint8_t)(socd_counter + newPresses);
                socd_counting = true;
                socd_lastPress = nowMs;
                socd_lastLoad = nowMs;
                socd_msgLen = SocD_BuildLoad(have, connected, socd_counter);
                SocD_Send(nowMs);
            }
            else if ((socd_counting == true) && ((uint32_t)(nowMs - socd_lastPress) < BMS_SOCD_LIVE_MS) &&
                     ((uint32_t)(nowMs - socd_lastLoad) >= BMS_SOCD_REFRESH_MS))
            {
                socd_lastLoad = nowMs;
                socd_msgLen = SocD_BuildLoad(have, connected, socd_counter);
                SocD_Send(nowMs);
            }
            else
            {
                /* screen off or nothing new */
            }
            break;
    }
}

uint32_t BmsSocDisplay_Sent(void)
{
    return socd_sent;
}

uint32_t BmsSocDisplay_Failed(void)
{
    return socd_failed;
}

#endif /* BMS_SOC_DISPLAY_UART */
