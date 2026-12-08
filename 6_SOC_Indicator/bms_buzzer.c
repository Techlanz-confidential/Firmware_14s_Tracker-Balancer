/**
 * @file  bms_buzzer.c
 * @brief Buzzer J14 hooks for find-my-battery (see bms_buzzer.h). BLE task only.
 */
#include "bms_buzzer.h"

#include <ti/drivers/GPIO.h>
#include "ti_drivers_config.h" /* CONFIG_GPIO_BUZZER (DIO7) */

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
    GPIO_write(CONFIG_GPIO_BUZZER, 0u);
}
