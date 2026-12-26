/**
 * @file  bms_buzzer.c
 * @brief Buzzer J14 state machine (see bms_buzzer.h). BLE task only.
 *
 * Priority: SLEEP/rail-off (always OFF) > FAULT (200/200 ms) >
 *           WARNING (200/1800 ms) > FIND (5 s Short-Short-Long-Short) > NONE.
 */
#include "bms_buzzer.h"

#include <ti/drivers/GPIO.h>
#include "ti_drivers_config.h" /* CONFIG_GPIO_BUZZER */

static uint8_t  buzzer_alert;
static bool     buzzer_findRequested;
static bool     buzzer_findStarted;
static uint32_t buzzer_patternStart;
static bool     buzzer_disabled; /* command 0x24: DIO7 is not ours */

/**
 * @brief Request the 5 s find-my-battery rhythm.
 *
 * The timestamp latches on the next BmsBuzzer_Service() pass once the BMS is
 * confirmed active with REG2 live. Requests are ignored while a fault or
 * warning holds priority.
 */
void BmsBuzzer_Start(void)
{
    if ((buzzer_alert == (uint8_t)BMS_BUZZER_ALERT_FAULT) ||
        (buzzer_alert == (uint8_t)BMS_BUZZER_ALERT_WARNING))
    {
        return;
    }

    buzzer_findRequested = true;
    buzzer_findStarted   = false;
}

/**
 * @brief End find-my-battery without disturbing an active fault or warning.
 */
void BmsBuzzer_StopFind(void)
{
    buzzer_findRequested = false;
    buzzer_findStarted   = false;
    if (buzzer_alert == (uint8_t)BMS_BUZZER_ALERT_FIND)
    {
        buzzer_alert = (uint8_t)BMS_BUZZER_ALERT_NONE;
        GPIO_write(CONFIG_GPIO_BUZZER, 0u);
    }
}

/**
 * @brief Silence the buzzer immediately: DIO low (Q4 off) and clear all alerts.
 */
void BmsBuzzer_Stop(void)
{
    buzzer_alert         = (uint8_t)BMS_BUZZER_ALERT_NONE;
    buzzer_findRequested = false;
    buzzer_findStarted   = false;
    GPIO_write(CONFIG_GPIO_BUZZER, 0u);
}

void BmsBuzzer_SetEnabled(bool bEnable)
{
    if (bEnable == (buzzer_disabled == false))
    {
        return;
    }
    if (bEnable == true)
    {
        GPIO_setConfig(CONFIG_GPIO_BUZZER, GPIO_CFG_OUTPUT | GPIO_CFG_OUT_LOW);
        buzzer_disabled = false;
    }
    else
    {
        BmsBuzzer_Stop();
        GPIO_setConfig(CONFIG_GPIO_BUZZER, GPIO_CFG_IN_PD);
        buzzer_disabled = true;
    }
}

bool BmsBuzzer_Enabled(void)
{
    return (buzzer_disabled == false);
}

void BmsBuzzer_Service(bool bActive, bool bRailOn, bool bFaultActive, bool bWarnActive, uint32_t u32NowMs)
{
    bool bOn = false;

    if (buzzer_disabled == true)
    {
        buzzer_findRequested = false;
        return;
    }

    /* Rule 1: In Sleep (or while REG2 is off), buzzer must ALWAYS stay OFF. */
    if ((bActive == false) || (bRailOn == false))
    {
        buzzer_alert         = (uint8_t)BMS_BUZZER_ALERT_NONE;
        buzzer_findRequested = false;
        buzzer_findStarted   = false;
        GPIO_write(CONFIG_GPIO_BUZZER, 0u);
        return;
    }

    /* Rule 5: FAULT > WARNING > FIND > NONE. */
    if (bFaultActive == true)
    {
        if (buzzer_alert != (uint8_t)BMS_BUZZER_ALERT_FAULT)
        {
            buzzer_alert        = (uint8_t)BMS_BUZZER_ALERT_FAULT;
            buzzer_patternStart = u32NowMs;
        }
        buzzer_findRequested = false;
        buzzer_findStarted   = false;
    }
    else if (bWarnActive == true)
    {
        if (buzzer_alert != (uint8_t)BMS_BUZZER_ALERT_WARNING)
        {
            buzzer_alert        = (uint8_t)BMS_BUZZER_ALERT_WARNING;
            buzzer_patternStart = u32NowMs;
        }
        buzzer_findRequested = false;
        buzzer_findStarted   = false;
    }
    else if (buzzer_findRequested == true)
    {
        if (buzzer_findStarted == false)
        {
            buzzer_findStarted  = true;
            buzzer_patternStart = u32NowMs;
        }
        buzzer_alert = (uint8_t)BMS_BUZZER_ALERT_FIND;
    }
    else
    {
        buzzer_alert = (uint8_t)BMS_BUZZER_ALERT_NONE;
    }

    switch ((BmsBuzzer_Alert)buzzer_alert)
    {
        case BMS_BUZZER_ALERT_FAULT:
            bOn = (((uint32_t)(u32NowMs - buzzer_patternStart) % BMS_BUZZER_FAULT_PERIOD_MS) <
                   BMS_BUZZER_FAULT_ON_MS);
            break;

        case BMS_BUZZER_ALERT_WARNING:
            bOn = (((uint32_t)(u32NowMs - buzzer_patternStart) % BMS_BUZZER_WARN_PERIOD_MS) <
                   BMS_BUZZER_WARN_ON_MS);
            break;

        case BMS_BUZZER_ALERT_FIND:
        {
            uint32_t u32Elapsed = (uint32_t)(u32NowMs - buzzer_patternStart);
            if (u32Elapsed >= BMS_BUZZER_FIND_DURATION_MS)
            {
                buzzer_alert         = (uint8_t)BMS_BUZZER_ALERT_NONE;
                buzzer_findRequested = false;
                buzzer_findStarted   = false;
                bOn                  = false;
            }
            else
            {
                /* Repeating 1 s identification sequence: Short - Short - Long - Short. */
                uint32_t u32Phase = u32Elapsed % BMS_BUZZER_FIND_PERIOD_MS;
                bOn = (u32Phase < 100u) ||
                      ((u32Phase >= 200u) && (u32Phase < 300u)) ||
                      ((u32Phase >= 400u) && (u32Phase < 700u)) ||
                      ((u32Phase >= 800u) && (u32Phase < 900u));
            }
            break;
        }

        case BMS_BUZZER_ALERT_NONE:
        default:
            bOn = false;
            break;
    }

    GPIO_write(CONFIG_GPIO_BUZZER, bOn ? 1u : 0u);
}
