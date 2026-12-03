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
static uint8_t socd_msgLen;     /* bytes in socd_msg, 0 = nothing to send         */
static UART2_Handle socd_uart;  /* NULL while closed                              */
static SocD_State socd_state;   /* OFF / BOOTING / READY                          */
static uint32_t socd_since;     /* ms when REG2 came on (boot delay)              */
static uint32_t socd_pressBase; /* SW1 press count already handled                */
static uint32_t socd_lastPress; /* ms of the last press (screen lit 10 s)         */
static uint32_t socd_lastLoad;  /* ms of the last LOAD (refresh every 5 s)        */
static uint32_t socd_lastSent;  /* ms of the last UART write (quiet detection)    */
static bool socd_sentOnce;      /* something sent since the display got power     */
static bool socd_counting;      /* a first press was shown: presses now advance   */
static bool socd_repeat;        /* send the last message once more (wake-up loss) */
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

static void SocD_Send(uint32_t nowMs)
{
    size_t written = 0u; /* bytes the driver took */
    /* 25 s or more since the last message: the STM8 may be asleep and lose this one. */
    bool quiet = (socd_sentOnce == true) && ((uint32_t)(nowMs - socd_lastSent) >= BMS_SOCD_QUIET_MS);

    if ((socd_msgLen == 0u) || (SocD_Open() == false)) /* nothing built, or UART would not open */
    {
        socd_failed++;

        return;
    }

    (void)UART2_write(socd_uart, socd_msg, socd_msgLen, &written); /* nonblocking: copies into the TX ring */

    if (written != (size_t)socd_msgLen) /* ring full: the message was not (all) queued */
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
    SocD_ParkPin(); /* GPIO_init drove DIO20 high; the STM8 has no power yet */
    socd_state = SOCD_OFF;
    socd_pressBase = BmsCore_ButtonPresses(); /* presses before start are not shown */
}

void BmsSocDisplay_Service(bool connected, uint32_t nowMs)
{
    bool have = BmsCore_GetReading(&socd_reading); /* latest reading, if any */
    /* The display runs from REG2: only talk while REG2 is commanded on. */
    bool powered = (have == true) && (socd_reading.reg2Live == (uint8_t)BMS_AFE_REG2_LIVE_ON);
    uint32_t presses = BmsCore_ButtonPresses(); /* debounced SW1 presses since start */
    uint32_t newPresses;                        /* presses not yet shown              */

    switch (socd_state)
    {
        case SOCD_OFF:                /* no display power: UART closed, DIO20 parked */
            socd_pressBase = presses; /* presses without display power are not kept */
            if (powered == true)      /* REG2 just came on: wait for the STM8 to start */
            {
                socd_state = SOCD_BOOTING;
                socd_since = nowMs;
            }

            break;

        case SOCD_BOOTING:        /* REG2 on, STM8 starting (1.8 s) */
            if (powered == false) /* REG2 went off again */
            {
                socd_state = SOCD_OFF;
                SocD_Close();
            }
            else if ((uint32_t)(nowMs - socd_since) >= BMS_SOCD_BOOT_MS) /* started: ready to show */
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

        case SOCD_READY: /* sending on presses */
        default:
            if (powered == false) /* REG2 off: close and park before the STM8 loses power */
            {
                socd_state = SOCD_OFF;
                SocD_Close();
                break;
            }

            if (socd_repeat == true) /* the previous message followed a quiet period: send it again */
            {
                socd_repeat = false;
                SocD_Send(nowMs); /* just sent: not quiet, so no third copy */
                break;
            }

            newPresses = presses - socd_pressBase; /* wrap-safe 32-bit difference */
            socd_pressBase = presses;

            if (newPresses != 0u) /* pressed: show the next screen with live values */
            {
                /* First press shows screen 0; every further press, one more. */
                socd_counter =
                    (socd_counting == false) ? (uint8_t)(newPresses - 1u) : (uint8_t)(socd_counter + newPresses);
                socd_counting = true;
                socd_lastPress = nowMs;
                socd_lastLoad = nowMs;
                socd_msgLen = SocD_BuildLoad(have, connected, socd_counter);
                SocD_Send(nowMs);
            }
            /* Screen still lit (10 s from the last press): refresh its values every 5 s. */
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

#else /* BMS_SOC_DISPLAY_UART == 0 */

#include "ti_drivers_config.h"

/* basic_ble.syscfg bmsSocDisplayUart must be false too: a SysConfig UART on
 * DIO20 starts with TX driven high and, with this module compiled out, nothing
 * would park it before the display (powered from REG2) is switched on. */
#if defined(CONFIG_UART2_SOC)
#error "basic_ble.syscfg has bmsSocDisplayUart = true but BMS_SOC_DISPLAY_UART is 0 (bms_features.h)"
#endif

#endif /* BMS_SOC_DISPLAY_UART */
