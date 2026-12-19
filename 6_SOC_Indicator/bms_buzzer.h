/**
 * @file  bms_buzzer.h
 * @brief Buzzer J14 hooks for find-my-battery. BLE task only.
 *
 * Hardware (schematic, MCU sheet): J14 is powered from +3.3V_LOAD, which is the
 * AFE's REG2 output, and switched by Q4 (BC847) whose base is driven from DIO7
 * through R39. SysConfig: CONFIG_GPIO_BUZZER, output, initially low.
 *
 * The sound pattern is not written yet: BmsBuzzer_Start() is an empty hook,
 * called by bms_find.c once REG2 is confirmed on. BmsBuzzer_Stop() drives DIO7
 * low and is always safe to call.
 */
#ifndef BMS_BUZZER_H
#define BMS_BUZZER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** Slow watch-out warning beep timing (200 ms chirp every 2.0 s). */
#define BMS_BUZZER_WARN_PERIOD_MS (2000u)
#define BMS_BUZZER_WARN_ON_MS     (200u)

/** @brief REG2 is on: start the find-my-battery sound (pattern still to be written). */
void BmsBuzzer_Start(void);

/** @brief Silence the buzzer: DIO low (Q4 off). */
void BmsBuzzer_Stop(void);

/**
 * @brief Step slow warning beep cadence from the 200 ms display/find task.
 *
 * Emits a 200 ms pulse every 2000 ms while @p bWarningActive and @p bRailOn are true,
 * and drives CONFIG_GPIO_BUZZER low whenever both are not satisfied.
 */
void BmsBuzzer_Service(bool bWarningActive, bool bRailOn, uint32_t u32NowMs);

#ifdef __cplusplus
}
#endif

#endif /* BMS_BUZZER_H */
