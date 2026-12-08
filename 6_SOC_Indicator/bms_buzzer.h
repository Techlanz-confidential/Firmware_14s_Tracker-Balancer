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

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief REG2 is on: start the find-my-battery sound (pattern still to be written). */
void BmsBuzzer_Start(void);

/** @brief Silence the buzzer: DIO7 low (Q4 off). */
void BmsBuzzer_Stop(void);

#ifdef __cplusplus
}
#endif

#endif /* BMS_BUZZER_H */
