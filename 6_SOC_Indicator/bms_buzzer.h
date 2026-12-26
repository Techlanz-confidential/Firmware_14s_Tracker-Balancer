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

/** Warning cadence: 200 ms ON / 1800 ms OFF. */
#define BMS_BUZZER_WARN_PERIOD_MS   (2000u)
#define BMS_BUZZER_WARN_ON_MS       (200u)

/** Fault cadence, a beep every 500 ms: 200 ms ON / 300 ms OFF. */
#define BMS_BUZZER_FAULT_PERIOD_MS  (500u)
#define BMS_BUZZER_FAULT_ON_MS      (200u)

/** Find-my-battery cadence: repeating 1 s Short-Short-Long-Short for 5 s. */
#define BMS_BUZZER_FIND_DURATION_MS (5000u)
#define BMS_BUZZER_FIND_PERIOD_MS   (1000u)

/** Active buzzer alert selection (priority: FAULT > WARNING > FIND > NONE). */
typedef enum
{
    BMS_BUZZER_ALERT_NONE = 0,
    BMS_BUZZER_ALERT_WARNING,
    BMS_BUZZER_ALERT_FAULT,
    BMS_BUZZER_ALERT_FIND
} BmsBuzzer_Alert;

/** @brief Request the 5 s find-my-battery tune (ignored while sleeping or in fault/warning). */
void BmsBuzzer_Start(void);

/** @brief Cancel find-my-battery without interrupting an active fault or warning. */
void BmsBuzzer_StopFind(void);

/**
 * @brief Switch the whole buzzer on or off (command 0x24): faults, warnings and find-my-battery.
 *
 * Off releases DIO7 (input, pulled down, so Q4 stays off); on makes it an output again. On after
 * every start of the board. Find-my-battery still shows itself on the display while it is off.
 */
void BmsBuzzer_SetEnabled(bool bEnable);

/** @brief The buzzer is switched on. */
bool BmsBuzzer_Enabled(void);

/** @brief Silence the buzzer immediately and clear all alert states (DIO low, Q4 off). */
void BmsBuzzer_Stop(void);

/**
 * @brief Step the buzzer alert state machine from the 100 ms active task.
 *
 * Rules:
 *   - Sleep (@p bActive == false) or REG2 off (@p bRailOn == false): always OFF, clears alerts.
 *   - Priority: FAULT (200/300 ms) > WARNING (200/1800 ms) > FIND (5 s rhythm) > NONE (OFF).
 */
void BmsBuzzer_Service(bool bActive, bool bRailOn, bool bFaultActive, bool bWarnActive, uint32_t u32NowMs);

#ifdef __cplusplus
}
#endif

#endif /* BMS_BUZZER_H */
