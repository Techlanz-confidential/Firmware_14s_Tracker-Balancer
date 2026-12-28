/**
 * @file  bms_soc_display.c
 * @brief SOC display over UART (see bms_soc_display.h). BLE task only.
 *
 *   OFF ----- SW1, find, Storage, or an alarm that needs the rail -----> WAIT_POWER
 *    ^                                                                       | the AFE has switched REG2 on
 *    |                                                                       v
 *    |                                                                    BOOTING (the display's own start)
 *    |                                                                       | BMS_SOCD_BOOT_MS
 *    +--- 10 s after the last press, no Storage, no alarm; or REG2 lost      v
 *         (UART closed, pin parked, then REG2 off) <--------------------- READY: LOAD message at once
 *                                                                         after a press, else every 5 s
 *
 *   The pin is parked while the display has no supply: a High TX pin would feed it through its input.
 */
#include "bms_soc_display.h"

#if (BMS_SOC_DISPLAY_UART == 1)

#include <stddef.h> /* size_t, NULL */
#include <string.h> /* memset       */

#include <ti/drivers/GPIO.h>   /* DIO20 parking                          */
#include <ti/drivers/UART2.h>  /* TX to the STM8                         */
#include "ti_drivers_config.h" /* CONFIG_UART2_SOC, CONFIG_GPIO_UART2_SOC_TX */

#include "2_AFE_Layer/bms_core.h"                 /* readings and SW1 presses       */
#include "1_Init/bms_version.h"              /* firmware version in the LOAD   */
#include "4_Models/bms/bms_models.h"         /* cycle count                    */
#include "5_Storage/bms_usage.h"
#include "6_SOC_Indicator/bms_buzzer.h"
#include "6_SOC_Indicator/indicator/protocol_build.h" /* indicator protocol v5 builder  */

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

static uint8_t socd_frame[PROTOCOL_MAX_LENGTH];
static UART2_Handle socd_uart;  /* NULL while closed                              */
static SocD_State socd_state;   /* OFF / BOOTING / READY                          */
static uint32_t socd_since;     /* ms when REG2 came on (boot delay)              */
static uint32_t socd_pressBase; /* SW1 press count already handled                */
static uint32_t socd_lastPress; /* ms of the last press (screen lit 10 s)         */
static uint32_t socd_lastLoad;  /* ms of the last LOAD (refresh every 5 s)        */
static uint32_t socd_lastOffRequest;
static bool socd_bootGrace, socd_offRequested, socd_hasManualWindow;
static bool socd_show, socd_dirty;
static uint8_t socd_counter;    /* screen counter in the LOAD header              */
static uint32_t socd_sent;      /* diagnostics: messages written                  */
static uint32_t socd_failed;    /* diagnostics: not written                       */

/*============================================================================*/
/*                                  UART                                      */
/*============================================================================*/

/**
 * @brief Park DIO20 UART TX in high-impedance GPIO_CFG_NO_DIR when display power (REG2) is off.
 */
static void SocD_ParkPin(void)
{
    /* No direction: output driver and input buffer off, so DIO20 cannot back-power STM8. */
    GPIO_setConfig(CONFIG_GPIO_UART2_SOC_TX, GPIO_CFG_NO_DIR);
}

/**
 * @brief Close CONFIG_UART2_SOC if open and park DIO20 safely before turning REG2 off.
 */
static void SocD_Close(void)
{
    /* Only close handle if UART2_open() succeeded earlier. */
    if (socd_uart != NULL)
    {
        UART2_close(socd_uart); /* returns DIO20 to its SysConfig GPIO setting */
        socd_uart = NULL;
    }

    SocD_ParkPin();
}

/**
 * @brief Open TX-only 9600-baud 8N2 non-blocking UART2 for driving the STM8 SOC indicator.
 *
 * @return true if UART handle is ready; false if driver open failed (pin stays parked).
 */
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

/**
 * @brief Convert millivolts to nearest indicator protocol centivolt (10 mV) value.
 *
 * @param[in] mv  Measured cell or pack voltage in mV.
 *
 * @return Rounded centivolts, or 0xFFFF sentinel if out of range / unmeasured.
 */
static uint16_t SocD_Cv(int32_t mv)
{
    int32_t cv = (mv + 5) / 10; /* round to the nearest 10 mV */

    return ((cv < 0) || (cv >= 0xFFFF)) ? 0xFFFFu : (uint16_t)cv;
}

/**
 * @brief Convert signed 0.1 degC thermistor reading into clamped whole int8 degC.
 *
 * @param[in] dc  NTC temperature in tenths of a degree Celsius.
 *
 * @return Signed temperature (-127..+127 C) for indicator LOAD temperature fields.
 */
static int8_t SocD_DegC(int16_t dc)
{
    int32_t whole = (dc >= 0) ? (((int32_t)dc + 5) / 10) : (((int32_t)dc - 5) / 10);

    return (int8_t)((whole > 127) ? 127 : ((whole < -127) ? -127 : whole));
}

/* LOAD from the latest reading; 0 if there is none or the cell count is not
 * one the indicator accepts (6, 12, 14, 18). */
/**
 * @brief Pack latest BmsAfe_Reading snapshot into a protocol v5 LOAD frame inside socd_frame.
 *
 * @param[in] r          Latest BmsAfe_Reading snapshot (or NULL if none ready).
 * @param[in] connected  True while BLE central is connected (sets status bit 1).
 * @param[in] counter    SW1 press screen counter (byte 3 of wire frame).
 *
 * @return Encoded LOAD frame length (50 B for 14S), or 0 if no reading or unsupported cell count.
 */
static uint8_t SocD_BuildLoad(const BmsAfe_Reading *r, bool connected, uint8_t counter)
{
    protocol_load_t load;
    uint32_t cycles = BmsUsage_Cycles(BmsModels_TotalCycles());
    uint8_t channel;
    uint8_t cell = 0u;
    int16_t minMv = INT16_MAX;
    int16_t maxMv = INT16_MIN;
    int16_t minDc = INT16_MAX;
    int16_t maxDc = INT16_MIN;

    if (r == NULL) /* nothing measured yet: no message */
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
    load.cycle_count = (uint16_t)((cycles > UINT16_MAX) ? UINT16_MAX : cycles); /* [9..10] as in 0xB1 */
    load.pack_voltage_cv = SocD_Cv((int32_t)((r->packMv > 0x7FFFFFFFu) ? 0x7FFFFFFFu : r->packMv)); /* [7..8] */
    load.imbalance_cv = (cell != 0u) ? SocD_Cv((int32_t)maxMv - minMv) : 0xFFFFu; /* [13..14] max - min cell */
    load.temp_max_c = (int8_t)-128; /* [11] not available unless measured below */
    load.temp_min_c = (int8_t)-128; /* [12] */

    if (r->ntcMeasured == true) /* NTC values valid across all configured sensors */
    {
        uint8_t ntcMask = BmsCore_NtcEnabledMask();
        bool    anyNtc = false;
        for (channel = 0u; channel < (uint8_t)(sizeof(r->ntcDc) / sizeof(r->ntcDc[0])); channel++)
        {
            if (((ntcMask & (uint8_t)(1u << channel)) != 0u) &&
                (r->ntcDc[channel] > BMS_AFE_NTC_OPEN_DC) &&
                (r->ntcDc[channel] < BMS_AFE_NTC_SHORT_DC))
            {
                minDc = (r->ntcDc[channel] < minDc) ? r->ntcDc[channel] : minDc;
                maxDc = (r->ntcDc[channel] > maxDc) ? r->ntcDc[channel] : maxDc;
                anyNtc = true;
            }
        }

        if (anyNtc == true)
        {
            load.temp_min_c = SocD_DegC(minDc);
            load.temp_max_c = SocD_DegC(maxDc);
        }
    }

    load.charging = (r->model.batteryState == 3u) ? 1u : 0u; /* [15] bit 0: chart CHARGE */
    load.ble_connected = (connected == true) ? 1u : 0u;      /* [15] bit 1               */
    load.time_to_full_min = 0xFFFFu;                         /* [16..17] not estimated   */
    load.sw_version_major = (uint8_t)BMS_FW_VERSION_MAJOR;   /* [19]                     */
    load.sw_version_minor = (uint8_t)BMS_FW_VERSION_MINOR;   /* [20]                     */

    return protocol_build_load(&load, counter, socd_frame); /* length (50 for 14S), 0 if refused */
}

/**
 * @brief Snapshot latest BmsAfe_Reading, encode LOAD packet, and enqueue non-blocking UART2 TX.
 *
 * @param[in] connected  True when BLE central is connected (forwarded into protocol_load_t).
 *
 * @return true if complete frame was copied into UART2 TX ring buffer; false otherwise.
 */
static bool SocD_Send(const BmsAfe_Reading *r, bool connected)
{
    size_t written = 0u;
    /* Encode latest AFE snapshot into protocol_load_t inside socd_frame. */
    uint8_t length = SocD_BuildLoad(r, connected, socd_counter);
    /* Open UART2 lazily only after REG2 has warmed up, then write entire message atomically. */
    if (length != 0u && SocD_Open())
    {
        (void)UART2_write(socd_uart, socd_frame, length, &written);
        if (written == length)
        {
            socd_sent++;
            return true;
        }
    }
    socd_failed++;
    return false;
}

/**
 * @brief Initialize SOC display module in main() right after Board_init() to park DIO20 TX.
 */
void BmsSocDisplay_Start(void)
{
    /* Close/park DIO20 immediately and latch initial SW1 press count baseline. */
    SocD_Close();
    socd_state = SOCD_OFF;
    socd_bootGrace = true;
    socd_offRequested = false;
    socd_hasManualWindow = false;
    socd_pressBase = BmsCore_ButtonPresses(NULL);
}

/**
 * @brief Power display ON either for a timed SW1/Find window (@p manual == true) or
 *        for Storage mode (@p manual == false).
 */
static void SocD_StartPower(bool manual, uint32_t nowMs)
{
    /* Any explicit power command ends boot grace delay immediately. */
    socd_bootGrace = false;
    if (manual)
    {
        /* Refresh 10 s illuminated window. */
        socd_lastPress = nowMs;
        socd_hasManualWindow = true;
    }
    if (socd_state == SOCD_OFF)
    {
        socd_state = SOCD_WAIT_POWER;
        socd_show = false;
        socd_dirty = false;
        socd_offRequested = false;
        BmsAfe_RequestReg2(true);
    }
}

/**
 * @brief Request REG2 display rail ON or OFF, opening/closing UART2 cleanly to match.
 *
 * @param[in] on     True to power display via AFE REG2 (3.3 V); false to park TX and power off.
 * @param[in] nowMs  Current millisecond timestamp for 10 s display dwell / off-retry timing.
 */
void BmsSocDisplay_RequestPower(bool on, uint32_t nowMs)
{
    /* Any explicit power command ends boot grace delay immediately. */
    socd_bootGrace = false;
    if (on)
    {
        SocD_StartPower(true, nowMs);
    }
    else
    {
        /* Park UART TX BEFORE asking AFE to cut REG2 so MCU never back-powers STM8 GPIOs. */
        SocD_Close(); /* release TX before the AFE can remove display power */
        socd_state = SOCD_OFF;
        socd_hasManualWindow = false;
        socd_lastOffRequest = nowMs;
        socd_offRequested = true;
        BmsAfe_RequestReg2(false);
    }
}

/**
 * @brief Scheduler task: step display power/boot state machine and transmit LOAD updates over UART2.
 *
 * @param[in] connected  True while a BLE central is connected (from app_main.c).
 */
void BmsSocDisplay_Service(bool connected)
{
    uint32_t pressMs;
    uint32_t presses = BmsCore_ButtonPresses(&pressMs);
    uint32_t nowMs = BmsCore_UptimeMs();
    /* Detect new debounced SW1 presses since last pass and wake REG2 if press is recent (< 10 s). */
    uint32_t count = presses - socd_pressBase;
    socd_pressBase = presses;
    if (count != 0u && nowMs - pressMs < BMS_SOCD_LIVE_MS)
    {
        BmsSocDisplay_RequestPower(true, pressMs);
        socd_counter = socd_show ? (uint8_t)(socd_counter + count) : (uint8_t)(count - 1u);
        socd_show = true;
        socd_dirty = true;
    }

    /* Keep SOC indicator communication (and REG2) continuously ON while in Storage mode
     * so live cell/SOC drain status remains visible; ONLY in Storage. Also keep REG2 powered
     * while an awake fault or warning is active so the buzzer has +3.3V_LOAD. */
    BmsAfe_Reading reading;
    bool haveReading = BmsCore_GetReading(&reading);
    bool inStorage = haveReading && (reading.storageActive == true);
    bool alertRail = (BmsCore_HasActiveFault() || (BmsCore_WarningMask() != 0u)) &&
                     (BmsCore_LowPower() == false) && (BmsBuzzer_Enabled() == true);
    if (inStorage)
    {
        if (socd_state == SOCD_OFF)
        {
            SocD_StartPower(false, nowMs);
        }
        if (!socd_show)
        {
            socd_counter = 0u;
            socd_show = true;
            socd_dirty = true;
        }
    }
    else if (alertRail && (socd_state == SOCD_OFF))
    {
        SocD_StartPower(false, nowMs);
    }

    BmsAfe_Reg2Live rail = BmsAfe_Reg2State();
    /* In OFF state, ensure REG2 powers down after boot grace period (and stays off on AFE POR). */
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
        else if (BmsCore_LowPower() && (rail != BMS_AFE_REG2_LIVE_ON))
        {
            /* Never wake the I2C bus every 3 s from Sleep just to re-poll OFF unless REG2 is ON. */
            return;
        }
        else if (socd_offRequested && (rail == BMS_AFE_REG2_LIVE_POWER_UP) &&
                 ((BmsAfe_Reg2Result() == BMS_AFE_REG2_NOT_UNSEALED) ||
                  (BmsAfe_Reg2Result() == BMS_AFE_REG2_REG1_UNEXPECTED) ||
                  (BmsAfe_Reg2Result() == BMS_AFE_REG2_VOLTAGE)))
        {
            /* Sealed/OTP-locked AFE cannot toggle REG2 until POR or unseal; avoid 3 s I2C retries. */
            return;
        }
        else if (!socd_offRequested || nowMs - socd_lastOffRequest >= BMS_SOCD_OFF_RETRY_MS)
        {
            /* Also covers a POR, a config reload, or a failed/expired OFF request. */
            BmsSocDisplay_RequestPower(false, nowMs);
        }
        return;
    }

    if (socd_hasManualWindow && ((nowMs - socd_lastPress) >= BMS_SOCD_LIVE_MS))
    {
        socd_hasManualWindow = false;
    }

    /* Power off display once Storage, alert rail, and 10 s manual/find windows end,
     * OR if REG2 unexpectedly dropped out (ignore transient LIVE_UNKNOWN during transitions). */
    if ((!inStorage && !alertRail && !socd_hasManualWindow) ||
        ((socd_state != SOCD_WAIT_POWER) && (rail != BMS_AFE_REG2_LIVE_ON) &&
         (rail != BMS_AFE_REG2_LIVE_UNKNOWN)))
    {
        BmsSocDisplay_RequestPower(false, nowMs);
        return;
    }
    /* Wait for AFE engine to confirm REG2 switch-on command completed before starting STM8 boot timer. */
    if (socd_state == SOCD_WAIT_POWER)
    {
        if (rail == BMS_AFE_REG2_LIVE_ON)
        {
            socd_since = nowMs;
            socd_state = SOCD_BOOTING;
        }
        return;
    }
    /* Wait STM8 power-on stabilization delay (BMS_SOCD_BOOT_MS) before driving UART frames. */
    if (socd_state == SOCD_BOOTING)
    {
        if (nowMs - socd_since < BMS_SOCD_BOOT_MS)
        {
            return;
        }
        socd_state = SOCD_READY;
    }
    /* Send LOAD immediately on press (dirty) or periodically every BMS_SOCD_REFRESH_MS (5 s). */
    if (socd_show && (socd_dirty || nowMs - socd_lastLoad >= BMS_SOCD_REFRESH_MS) &&
        SocD_Send(haveReading ? &reading : NULL, connected))
    {
        socd_dirty = false;
        socd_lastLoad = nowMs;
    }
}

/**
 * @brief Return total protocol v5 LOAD frames successfully queued to UART2.
 */
uint32_t BmsSocDisplay_Sent(void)
{
    return socd_sent;
}

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
/**
 * @brief Trigger the existing SOC indicator display sequence without simulating SW1.
 */
bool BmsSocDisplay_TriggerTest(uint32_t nowMs)
{
    BmsSocDisplay_RequestPower(true, nowMs);
    socd_counter = socd_show ? (uint8_t)(socd_counter + 1u) : 0u;
    socd_show = true;
    socd_dirty = true;
    return true;
}
#endif

/**
 * @brief Return count of failed display build/UART transmission attempts.
 */
uint32_t BmsSocDisplay_Failed(void)
{
    return socd_failed;
}

#else /* BMS_SOC_DISPLAY_UART == 0 */

#include "ti_drivers_config.h"

/* IBIS_Trkr_Main.syscfg bmsSocDisplayUart must be false too: a SysConfig UART on
 * DIO20 starts with TX driven high and, with this module compiled out, nothing
 * would park it before the display (powered from REG2) is switched on. */
#if defined(CONFIG_UART2_SOC)
#error "IBIS_Trkr_Main.syscfg has bmsSocDisplayUart = true but BMS_SOC_DISPLAY_UART is 0 (bms_features.h)"
#endif

#endif /* BMS_SOC_DISPLAY_UART */
