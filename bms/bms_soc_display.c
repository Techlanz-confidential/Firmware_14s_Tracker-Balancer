/**
 * @file  bms_soc_display.c
 * @brief SOC display over UART (see bms_soc_display.h). BLE task only.
 */
#include "bms_soc_display.h"

#if (BMS_SOC_DISPLAY_UART == 1)

#include <stddef.h> /* size_t, NULL */
#include <string.h> /* memset       */

#include <ti/drivers/GPIO.h>   /* DIO20 parking                          */
#include <ti/drivers/UART2.h>  /* TX to the STM8                         */
#include "ti_drivers_config.h" /* CONFIG_UART2_SOC, CONFIG_GPIO_UART2_SOC_TX */

#include "bms_core.h"                 /* readings and SW1 presses       */
#include "bms_version.h"              /* firmware version in the LOAD   */
#include "indicator/protocol_build.h" /* indicator protocol v5 builder  */

#if !defined(CONFIG_UART2_SOC) || !defined(CONFIG_GPIO_UART2_SOC_TX)
#error "BMS_SOC_DISPLAY_UART needs a SysConfig UART2 named CONFIG_UART2_SOC, TX only on DIO20"
#endif

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

typedef enum
{
    SOCD_OFF = 0, /* REG2 not commanded on: UART closed, DIO20 high impedance */
    SOCD_WAIT_POWER,
    SOCD_BOOTING, /* REG2 on, STM8 starting                                   */
    SOCD_READY    /* sending on presses                                        */
} SocD_State;

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsAfe_Reading socd_reading; /* latest reading (copied each service pass)      */
/* Message buffer: PROTOCOL_MAX_LENGTH = 58 bytes = a LOAD for 18 cells
 * (22 fixed bytes + 2 per cell); 14S needs 22 + 28 = 50. */
static uint8_t socd_msg[PROTOCOL_MAX_LENGTH];
static UART2_Handle socd_uart;  /* NULL while closed                              */
static SocD_State socd_state;   /* OFF / BOOTING / READY                          */
static uint32_t socd_since;     /* ms when REG2 came on (boot delay)              */
static uint32_t socd_pressBase; /* SW1 press count already handled                */
static uint32_t socd_lastPress; /* ms of the last press (screen lit 10 s)         */
static uint32_t socd_lastLoad;  /* ms of the last LOAD (refresh every 5 s)        */
static uint32_t socd_lastOffRequest;
static bool socd_bootGrace, socd_offRequested;
static bool socd_show, socd_dirty, socd_firstFrame;
static uint8_t socd_counter;    /* screen counter in the LOAD header              */
static uint32_t socd_sent;      /* diagnostics: messages written                  */
static uint32_t socd_failed;    /* diagnostics: not written                       */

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

    if (socd_uart != NULL) /* already open */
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

    if (socd_uart == NULL) /* driver refused: keep the pin parked, retry on the next message */
    {
        SocD_ParkPin();

        return false;
    }

    return true;
}

/*============================================================================*/
/*                                 MESSAGES                                   */
/*============================================================================*/

/* mV -> centivolts (rounded), the protocol's voltage unit; 0xFFFF = not available. */
static uint16_t SocD_Cv(int32_t mv)
{
    int32_t cv = (mv + 5) / 10; /* round to the nearest 10 mV */

    return ((cv < 0) || (cv >= 0xFFFF)) ? 0xFFFFu : (uint16_t)cv;
}

/* 0.1 degC -> whole degC rounded half away from zero, clamped to int8 (-128 = not available). */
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

    if (haveReading == false) /* nothing measured yet: no message */
    {
        return 0u;
    }

    (void)memset(&load, 0, sizeof(load)); /* every field not set below reads 0 */

    /* Used cells in channel order; bounded by both the 16 channels and the 18-cell protocol limit. */
    for (channel = 0u; (channel < BMS_AFE_CHANNELS) && (cell < PROTOCOL_MAX_CELLS); channel++)
    {
        if ((r->cellMap & (1u << channel)) != 0u) /* channel used on this pack */
        {
            int16_t mv = r->channelMv[channel];
            load.cell_voltage_cv[cell] = SocD_Cv(mv);
            minMv = (mv < minMv) ? mv : minMv;
            maxMv = (mv > maxMv) ? mv : maxMv;
            cell++;
        }
    }

    /* LOAD v5 byte positions (protocol_build.c): [0] version, [1] type, [2] length,
     * [3] counter, then the fields below, cells from [21], CRC-8 last. */
    load.cell_count = cell; /* [4]: must be 6, 12, 14 or 18, else the builder returns 0 */
    load.soc_percent = ((r->model.ready != 0u) && (r->model.socPercent <= 100u)) ? r->model.socPercent : 0u; /* [5] */
    load.soh_percent = 100u; /* [6] no SOH estimate */
    load.cycle_count = 0u;   /* [9..10] no cycle counter on this board yet */
    load.pack_voltage_cv = SocD_Cv((int32_t)((r->stackMv > 0x7FFFFFFFu) ? 0x7FFFFFFFu : r->stackMv)); /* [7..8] */
    load.imbalance_cv = (cell != 0u) ? SocD_Cv((int32_t)maxMv - minMv) : 0xFFFFu; /* [13..14] max - min cell */
    load.temp_max_c = (int8_t)-128; /* [11] not available unless measured below */
    load.temp_min_c = (int8_t)-128; /* [12] */

    if (r->ntcMeasured == true) /* NTC values valid */
    {
        for (channel = 0u; channel < (uint8_t)(sizeof(r->ntcDc) / sizeof(r->ntcDc[0])); channel++) /* 6 pins */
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

    load.charging = (r->model.batteryState == 3u) ? 1u : 0u; /* [15] bit 0: chart CHARGE */
    load.ble_connected = (connected == true) ? 1u : 0u;      /* [15] bit 1               */
    load.time_to_full_min = 0xFFFFu;                         /* [16..17] not estimated   */
    load.sw_version_major = (uint8_t)BMS_FW_VERSION_MAJOR;   /* [19]                     */
    load.sw_version_minor = (uint8_t)BMS_FW_VERSION_MINOR;   /* [20]                     */

    return protocol_build_load(&load, counter, socd_msg); /* length (50 for 14S), 0 if refused */
}

static bool SocD_Send(bool connected)
{
    size_t written = 0u;
    uint8_t length = SocD_BuildLoad(BmsCore_GetReading(&socd_reading), connected, socd_counter);
    if (length != 0u && SocD_Open())
    {
        (void)UART2_write(socd_uart, socd_msg, length, &written);
        if (written == length)
        {
            socd_sent++;
            return true;
        }
    }
    socd_failed++;
    return false;
}

void BmsSocDisplay_Start(void)
{
    SocD_Close();
    socd_state = SOCD_OFF;
    socd_bootGrace = true;
    socd_offRequested = false;
    socd_pressBase = BmsCore_ButtonPresses();
}

/* BLE task only. Explicit BLE power requests use the same timeout as SW1. */
void BmsSocDisplay_RequestPower(bool on, uint32_t nowMs)
{
    socd_bootGrace = false;
    if (on)
    {
        socd_lastPress = nowMs;
        if (socd_state == SOCD_OFF)
        {
            socd_state = SOCD_WAIT_POWER;
            socd_show = false;
            socd_dirty = false;
            socd_firstFrame = true;
            socd_offRequested = false;
            BmsAfe_RequestReg2(true);
        }
    }
    else
    {
        SocD_Close(); /* release TX before the AFE can remove display power */
        socd_state = SOCD_OFF;
        socd_lastOffRequest = nowMs;
        socd_offRequested = true;
        BmsAfe_RequestReg2(false);
    }
}

void BmsSocDisplay_Service(bool connected, uint32_t nowMs)
{
    uint32_t presses = BmsCore_ButtonPresses();
    uint32_t count = presses - socd_pressBase;
    socd_pressBase = presses;
    if (count != 0u)
    {
        BmsSocDisplay_RequestPower(true, nowMs);
        socd_counter = socd_show ? (uint8_t)(socd_counter + count) : (uint8_t)(count - 1u);
        socd_show = true;
        socd_dirty = true;
    }

    BmsAfe_Reg2Live rail = BmsAfe_Reg2State();
    if (socd_state == SOCD_OFF)
    {
        if (socd_bootGrace && nowMs < BMS_SOCD_STARTUP_MS)
        {
            return;
        }
        socd_bootGrace = false;
        if (rail == BMS_AFE_REG2_LIVE_OFF)
        {
            socd_offRequested = false;
        }
        else if (!socd_offRequested || nowMs - socd_lastOffRequest >= BMS_SOCD_OFF_RETRY_MS)
        {
            /* Also covers a POR, a config reload, or a failed/expired OFF request. */
            BmsSocDisplay_RequestPower(false, nowMs);
        }
        return;
    }

    if (nowMs - socd_lastPress >= BMS_SOCD_LIVE_MS ||
        (socd_state != SOCD_WAIT_POWER && rail != BMS_AFE_REG2_LIVE_ON))
    {
        BmsSocDisplay_RequestPower(false, nowMs);
        return;
    }
    if (socd_state == SOCD_WAIT_POWER)
    {
        if (rail == BMS_AFE_REG2_LIVE_ON)
        {
            socd_since = nowMs;
            socd_state = SOCD_BOOTING;
        }
        return;
    }
    if (socd_state == SOCD_BOOTING)
    {
        if (nowMs - socd_since < BMS_SOCD_BOOT_MS)
        {
            return;
        }
        socd_state = SOCD_READY;
    }
    if (socd_show && (socd_dirty || nowMs - socd_lastLoad >= BMS_SOCD_REFRESH_MS) && SocD_Send(connected))
    {
        if (socd_firstFrame)
        {
            socd_lastPress = nowMs; /* give the user ten seconds after the first valid LOAD */
            socd_firstFrame = false;
        }
        socd_dirty = false;
        socd_lastLoad = nowMs;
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

#else /* BMS_SOC_DISPLAY_UART == 0 */

#include "ti_drivers_config.h"

/* basic_ble.syscfg bmsSocDisplayUart must be false too: a SysConfig UART on
 * DIO20 starts with TX driven high and, with this module compiled out, nothing
 * would park it before the display (powered from REG2) is switched on. */
#if defined(CONFIG_UART2_SOC)
#error "basic_ble.syscfg has bmsSocDisplayUart = true but BMS_SOC_DISPLAY_UART is 0 (bms_features.h)"
#endif

#endif /* BMS_SOC_DISPLAY_UART */
