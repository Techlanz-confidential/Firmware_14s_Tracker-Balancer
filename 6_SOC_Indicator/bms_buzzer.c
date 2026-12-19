/**
 * @file  bms_buzzer.c
 * @brief Buzzer J14 hooks for find-my-battery (see bms_buzzer.h). BLE task only.
 */
#include "bms_buzzer.h"

#include <ti/drivers/GPIO.h>
#include "ti_drivers_config.h" /* CONFIG_GPIO_BUZZER (DIO7) */

static bool     buzzer_warnActive;
static uint32_t buzzer_warnStartMs;

/**
 * @brief Start the find-my-battery sound. Called only while REG2 (+3.3V_LOAD) is on.
 *
 * Empty on purpose: the buzzer pattern (DIO7 drive, tone or on/off cadence) is
 * added later. Until then find-my-battery only switches REG2 on.
 */
void BmsBuzzer_Start(void)
{
}

/**
 * @brief Silence the buzzer: DIO7 low, so Q4 is off and J14 draws nothing.
 */
void BmsBuzzer_Stop(void)
{
    buzzer_warnActive = false;
    GPIO_write(CONFIG_GPIO_BUZZER, 0u);
}

void BmsBuzzer_Service(bool bWarningActive, bool bRailOn, uint32_t u32NowMs)
{
    bool bOn;

    if ((bWarningActive == false) || (bRailOn == false))
    {
        if (buzzer_warnActive == true)
        {
            buzzer_warnActive = false;
        }
        GPIO_write(CONFIG_GPIO_BUZZER, 0u);
        return;
    }

    if (buzzer_warnActive == false)
    {
        buzzer_warnActive  = true;
        buzzer_warnStartMs = u32NowMs;
    }

    bOn = (((uint32_t)(u32NowMs - buzzer_warnStartMs) % BMS_BUZZER_WARN_PERIOD_MS) < BMS_BUZZER_WARN_ON_MS);
    GPIO_write(CONFIG_GPIO_BUZZER, bOn ? 1u : 0u);
}
