/**
 * @file  bms_soc_display.c
 * @brief SOC display over hardware UART2 (protocol v8, 115200 8N1). BLE task only.
 *
 *   OFF ----- SW1, Storage, awake fault/warning, or OTA -----> WAIT_POWER
 *    ^                                                              | AFE switched REG2 on
 *    |                                                              v
 *    |                                                           BOOTING (STM8 start-up)
 *    |                                                              | BMS_SOCD_BOOT_MS
 *    +--- 10 s after last press (no Storage/alert/OTA) or REG2 lost v
 *         (UART closed, pin parked, then REG2 off) <------------ READY: LOAD immediately on press,
 *                                                                flag/OTA change, else every 5 s
 *
 *   The TX pin is parked high-Z while the display has no supply so DIO20 cannot back-power STM8.
 */
#include "bms_soc_display.h"

#if (BMS_SOC_DISPLAY_UART == 1)

#include <stddef.h> /* size_t, NULL */
#include <string.h> /* memset       */

#include <ti/drivers/GPIO.h>   /* DIO20 parking                            */
#include <ti/drivers/UART2.h>  /* TX to the STM8                           */
#include "ti_drivers_config.h" /* CONFIG_UART2_SOC, CONFIG_GPIO_UART2_SOC_TX */

#include "1_Init/bms_version.h"                       /* firmware version in LOAD      */
#include "2_AFE_Layer/bms_core.h"                     /* readings, faults, warnings    */
#include "2_AFE_Layer/bms_faults.h"                   /* frozen fault bitmask          */
#include "4_Models/bms/bms_models.h"                  /* cycle count                   */
#include "5_Storage/bms_usage.h"
#include "6_SOC_Indicator/indicator/protocol_build.h" /* indicator protocol v8 builder */

#if !defined(CONFIG_UART2_SOC) || !defined(CONFIG_GPIO_UART2_SOC_TX)
#error "BMS_SOC_DISPLAY_UART needs a SysConfig UART2 named CONFIG_UART2_SOC, TX only on DIO20"
#endif

/* Customer-visible fault mask: frozen BMS faults plus AFE internal failure and 10 s comm loss. */
#define SOCD_FAULT_MASK (BMS_FAULT_MASK_BMS | BMS_FAULT_AFE_FAIL | BMS_FAULT_AFE_LOST)

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

typedef enum
{
    SOCD_OFF = 0, /* REG2 not commanded on: UART closed, DIO20 high impedance */
    SOCD_WAIT_POWER,
    SOCD_BOOTING, /* REG2 on, STM8 starting                                   */
    SOCD_READY    /* sending LOAD frames                                      */
} SocD_State;

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static uint8_t socd_frame[PROTOCOL_MAX_LENGTH];
static UART2_Handle socd_uart;  /* NULL while closed                              */
static SocD_State socd_state;   /* OFF / WAIT_POWER / BOOTING / READY             */
static uint32_t socd_since;     /* ms when REG2 came on (boot delay)              */
static uint32_t socd_pressBase; /* SW1 press count already handled                */
static uint32_t socd_lastPress; /* ms of the last press (screen lit 10 s)         */
static uint32_t socd_lastLoad;  /* ms of the last LOAD (refresh every 5 s)        */
static uint32_t socd_lastOffRequest;
static bool socd_bootGrace, socd_offRequested, socd_hasManualWindow;
static bool socd_show, socd_dirty, socd_everSent;
static uint8_t socd_counter;    /* screen counter in the LOAD header              */
static uint32_t socd_lastFaults;
static uint8_t socd_lastWarns;
static bool socd_otaActive, socd_lastSentOtaActive;
static uint8_t socd_otaPercent, socd_lastSentOtaPct;
static uint32_t socd_sent;      /* diagnostics: messages written                  */
static uint32_t socd_failed;    /* diagnostics: not written                       */

/*============================================================================*/
/*                                  UART                                      */
/*============================================================================*/

static void SocD_ParkPin(void)
{
    GPIO_setConfig(CONFIG_GPIO_UART2_SOC_TX, GPIO_CFG_NO_DIR);
}

static void SocD_Close(void)
{
    if (socd_uart != NULL)
    {
        UART2_close(socd_uart);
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
    /* Hardware UART1 on STM8 receives 8N1 directly (no bit-banging). */
    params.stopBits = UART2_StopBits_1;
    params.writeMode = UART2_Mode_NONBLOCKING;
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

static uint32_t SocD_ActiveFaults(const BmsAfe_Reading *r)
{
    return (r != NULL) ? (r->activeAfeFaults & SOCD_FAULT_MASK) : 0u;
}

static uint8_t SocD_BuildLoad(const BmsAfe_Reading *r, bool connected, uint8_t counter,
                              uint32_t *outFaults, uint8_t *outWarns)
{
    protocol_load_t load;
    uint32_t cycles = BmsUsage_Cycles(BmsModels_TotalCycles());
    uint32_t faults = SocD_ActiveFaults(r);
    uint8_t warns = BmsCore_WarningMask();
    bool commLost = (faults & BMS_FAULT_AFE_LOST) != 0u;
    uint8_t channel;
    uint8_t cell = 0u;
    int16_t minMv = INT16_MAX;
    int16_t maxMv = INT16_MIN;
    int16_t minDc = INT16_MAX;
    int16_t maxDc = INT16_MIN;

    if (outFaults != NULL)
    {
        *outFaults = faults;
    }
    if (outWarns != NULL)
    {
        *outWarns = warns;
    }

    if (r == NULL)
    {
        return 0u;
    }

    (void)memset(&load, 0, sizeof(load));

    for (channel = 0u; (channel < BMS_AFE_CHANNELS) && (cell < PROTOCOL_MAX_CELLS); channel++)
    {
        if ((r->cellMap & (1u << channel)) != 0u)
        {
            if (commLost)
            {
                load.cell_voltage_cv[cell] = 0xFFFFu;
            }
            else
            {
                int16_t mv = r->channelMv[channel];
                load.cell_voltage_cv[cell] = SocD_Cv(mv);
                minMv = (mv < minMv) ? mv : minMv;
                maxMv = (mv > maxMv) ? mv : maxMv;
            }
            cell++;
        }
    }

    load.cell_count = cell;
    load.soc_percent = ((r->model.ready != 0u) && (r->model.socPercent <= 100u)) ? r->model.socPercent : 0u;
    load.soh_percent = 100u;
    load.cycle_count = (uint16_t)((cycles > UINT16_MAX) ? UINT16_MAX : cycles);
    load.pack_voltage_cv = commLost ? 0xFFFFu : SocD_Cv((int32_t)((r->packMv > 0x7FFFFFFFu) ? 0x7FFFFFFFu : r->packMv));
    load.imbalance_cv = (commLost || (cell == 0u)) ? 0xFFFFu : SocD_Cv((int32_t)maxMv - minMv);
    load.temp_max_c = (int8_t)-128;
    load.temp_min_c = (int8_t)-128;

    if (!commLost && (r->ntcMeasured == true))
    {
        uint8_t ntcMask = BmsCore_NtcEnabledMask();
        bool anyNtc = false;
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

    load.charging = (r->model.batteryState == 3u) ? 1u : 0u;
    load.ble_connected = (connected == true) ? 1u : 0u;
    load.ota_active = socd_otaActive ? 1u : 0u;
    load.ota_percent = socd_otaActive ? socd_otaPercent : 0u;
    load.time_to_full_min = 0xFFFFu;
    load.sw_version_major = (uint8_t)BMS_FW_VERSION_MAJOR;
    load.sw_version_minor = (uint8_t)BMS_FW_VERSION_MINOR;
    load.fault_flags = faults;
    load.warning_flags = warns;
    load.flight_time_min = 83u; /* dummy placeholder (1h 23m) until flight-time estimation is enabled */

    return protocol_build_load(&load, counter, socd_frame);
}

static bool SocD_Send(const BmsAfe_Reading *r, bool connected)
{
    size_t written = 0u;
    uint32_t faults = 0u;
    uint8_t warns = 0u;
    uint8_t length = SocD_BuildLoad(r, connected, socd_counter, &faults, &warns);

    if ((length != 0u) && SocD_Open())
    {
        (void)UART2_write(socd_uart, socd_frame, length, &written);
        if (written == length)
        {
            socd_sent++;
            socd_everSent = true;
            socd_lastFaults = faults;
            socd_lastWarns = warns;
            socd_lastSentOtaActive = socd_otaActive;
            socd_lastSentOtaPct = socd_otaActive ? socd_otaPercent : 0u;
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
    socd_hasManualWindow = false;
    socd_everSent = false;
    socd_otaActive = false;
    socd_otaPercent = 0u;
    socd_lastSentOtaActive = false;
    socd_lastSentOtaPct = 0u;
    socd_lastFaults = 0u;
    socd_lastWarns = 0u;
    socd_pressBase = BmsCore_ButtonPresses(NULL);
}

static void SocD_StartPower(bool manual, uint32_t nowMs)
{
    socd_bootGrace = false;
    if (manual)
    {
        socd_lastPress = nowMs;
        socd_hasManualWindow = true;
    }
    if (socd_state == SOCD_OFF)
    {
        socd_state = SOCD_WAIT_POWER;
        socd_show = false;
        socd_dirty = false;
        socd_everSent = false;
        socd_offRequested = false;
        BmsAfe_RequestReg2(true);
    }
}

void BmsSocDisplay_RequestPower(bool on, uint32_t nowMs)
{
    socd_bootGrace = false;
    if (on)
    {
        SocD_StartPower(true, nowMs);
    }
    else
    {
        SocD_Close();
        socd_state = SOCD_OFF;
        socd_hasManualWindow = false;
        socd_everSent = false;
        socd_lastOffRequest = nowMs;
        socd_offRequested = true;
        BmsAfe_RequestReg2(false);
    }
}

void BmsSocDisplay_SetOtaState(bool active, uint8_t percent)
{
    uint8_t clamped = (percent > 100u) ? 100u : percent;

    if (active != socd_otaActive)
    {
        socd_otaActive = active;
        socd_otaPercent = active ? clamped : 0u;
        socd_dirty = true;
        if (active && !socd_show)
        {
            socd_counter = 0u;
            socd_show = true;
        }
    }
    else if (active && (clamped != socd_otaPercent))
    {
        socd_otaPercent = clamped;
        if ((clamped == 0u) || (clamped == 100u) ||
            (clamped >= (uint8_t)(socd_lastSentOtaPct + 2u)) ||
            ((uint8_t)(clamped + 2u) <= socd_lastSentOtaPct))
        {
            socd_dirty = true;
        }
    }
}

void BmsSocDisplay_FlushOta(bool active, uint8_t percent)
{
    BmsSocDisplay_SetOtaState(active, percent);
    if ((socd_state == SOCD_READY) && (socd_uart != NULL))
    {
        BmsAfe_Reading reading;
        bool haveReading = BmsCore_GetReading(&reading);
        if (SocD_Send(haveReading ? &reading : NULL, true))
        {
            socd_dirty = false;
            socd_lastLoad = BmsCore_UptimeMs();
        }
    }
}

bool BmsSocDisplay_IsOtaTxActive(void)
{
    return (socd_uart != NULL) && socd_otaActive;
}

void BmsSocDisplay_Service(bool connected)
{
    uint32_t pressMs;
    uint32_t presses = BmsCore_ButtonPresses(&pressMs);
    uint32_t nowMs = BmsCore_UptimeMs();
    uint32_t count = presses - socd_pressBase;
    BmsAfe_Reading reading;
    bool haveReading;
    bool inStorage;
    uint8_t warns;
    uint32_t faults;
    bool alertRail;
    bool holdRail;

    socd_pressBase = presses;
    if ((count != 0u) && ((nowMs - pressMs) < BMS_SOCD_LIVE_MS))
    {
        BmsSocDisplay_RequestPower(true, pressMs);
        socd_counter = socd_show ? (uint8_t)(socd_counter + count) : (uint8_t)(count - 1u);
        socd_show = true;
        socd_dirty = true;
    }

    haveReading = BmsCore_GetReading(&reading);
    inStorage = haveReading && (reading.storageActive == true);
    warns = BmsCore_WarningMask();
    faults = SocD_ActiveFaults(haveReading ? &reading : NULL);
    /* Keep REG2 powered for active faults/warnings while awake (even if buzzer is muted),
     * and always keep it powered while an OTA firmware update is running. */
    alertRail = (BmsCore_HasActiveFault() || (warns != 0u)) && (BmsCore_LowPower() == false);
    holdRail = inStorage || alertRail || socd_otaActive;

    if (holdRail)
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

    BmsAfe_Reg2Live rail = BmsAfe_Reg2State();
    if (socd_state == SOCD_OFF)
    {
        if (socd_bootGrace && (nowMs < BMS_SOCD_STARTUP_MS))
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
            return;
        }
        else if (socd_offRequested && (rail == BMS_AFE_REG2_LIVE_POWER_UP) &&
                 ((BmsAfe_Reg2Result() == BMS_AFE_REG2_NOT_UNSEALED) ||
                  (BmsAfe_Reg2Result() == BMS_AFE_REG2_REG1_UNEXPECTED) ||
                  (BmsAfe_Reg2Result() == BMS_AFE_REG2_VOLTAGE)))
        {
            return;
        }
        else if (!socd_offRequested || ((nowMs - socd_lastOffRequest) >= BMS_SOCD_OFF_RETRY_MS))
        {
            BmsSocDisplay_RequestPower(false, nowMs);
        }
        return;
    }

    if (socd_hasManualWindow && ((nowMs - socd_lastPress) >= BMS_SOCD_LIVE_MS))
    {
        socd_hasManualWindow = false;
    }

    if ((!holdRail && !socd_hasManualWindow) ||
        ((socd_state != SOCD_WAIT_POWER) && (rail != BMS_AFE_REG2_LIVE_ON) &&
         (rail != BMS_AFE_REG2_LIVE_UNKNOWN)))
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
        if ((nowMs - socd_since) < BMS_SOCD_BOOT_MS)
        {
            return;
        }
        socd_state = SOCD_READY;
    }

    /* Send immediately (keeping press counter) if faults, warnings, or OTA state changed. */
    if (socd_show &&
        ((faults != socd_lastFaults) || (warns != socd_lastWarns) ||
         (socd_otaActive != socd_lastSentOtaActive)))
    {
        socd_dirty = true;
    }

    if (socd_show &&
        ((socd_dirty && (!socd_everSent || ((nowMs - socd_lastLoad) >= BMS_SOCD_MIN_GAP_MS))) ||
         (!socd_everSent || ((nowMs - socd_lastLoad) >= BMS_SOCD_REFRESH_MS))) &&
        SocD_Send(haveReading ? &reading : NULL, connected))
    {
        socd_dirty = false;
        socd_lastLoad = nowMs;
    }
}

uint32_t BmsSocDisplay_Sent(void)
{
    return socd_sent;
}

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
bool BmsSocDisplay_TriggerTest(uint32_t nowMs)
{
    BmsSocDisplay_RequestPower(true, nowMs);
    socd_counter = socd_show ? (uint8_t)(socd_counter + 1u) : 0u;
    socd_show = true;
    socd_dirty = true;
    return true;
}
#endif

uint32_t BmsSocDisplay_Failed(void)
{
    return socd_failed;
}

#else /* BMS_SOC_DISPLAY_UART == 0 */

#include "ti_drivers_config.h"

#if defined(CONFIG_UART2_SOC)
#error "IBIS_Trkr_Main.syscfg has bmsSocDisplayUart = true but BMS_SOC_DISPLAY_UART is 0 (bms_features.h)"
#endif

#endif /* BMS_SOC_DISPLAY_UART */
