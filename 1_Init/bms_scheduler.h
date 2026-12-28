/**
 * @file  bms_scheduler.h
 * @brief Cooperative bare-metal task scheduler driven by the CC2340 internal 48-bit RTC.
 *
 * App_RunScheduledTasks calls each service directly in app_main.c.
 * The scheduler keeps only timing data. Services run in BLE task context from a single RTC-backed ClockP wake
 * timer. Time comparisons use wrap-safe unsigned modular arithmetic (Andrei Chichak,
 * embedded.fm "Scheduling Code on Bare Metal") so 32-bit millisecond and 48-bit RTC
 * rollovers never cause missed tasks or integer overflows.
 */
#ifndef BMS_SCHEDULER_H
#define BMS_SCHEDULER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

/** @brief Maximum number of cooperative tasks managed by the scheduler. */
#define BMS_SCHED_MAX_TASKS (8u)

/** @brief 48-bit CC2340 RTC counter bitmask (8 us per tick). */
#define BMS_SCHED_RTC_MASK_48 (0xFFFFFFFFFFFFULL)

/** @brief Number of 8 us RTC ticks per millisecond. */
#define BMS_SCHED_RTC_TICKS_PER_MS (125u)

/** @brief Minimum wake timer interval in milliseconds to avoid busy waking. */
#define BMS_SCHED_MIN_WAKE_MS (20u)

/** @brief Maximum wake timer interval in milliseconds (low-power standby ceiling). */
#define BMS_SCHED_MAX_WAKE_MS (2000u)

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

/** @brief Scheduler lifecycle state machine states. */
typedef enum
{
    BMS_SCHED_STATE_UNINIT = 0u, /**< Not initialized yet.                    */
    BMS_SCHED_STATE_READY,       /**< Initialized, timing slots ready.  */
    BMS_SCHED_STATE_RUNNING      /**< Wake timer active and dispatching.      */
} BmsSched_State;

/* App_RunScheduledTasks is the one direct call into app_main.c per dispatch.
 * The period array is copied during initialization. Slot indices are fixed. */
bool BmsSched_Init(uint64_t rtc8Us, const uint16_t *periodsMs, uint8_t count);
uint8_t App_RunScheduledTasks(uint32_t nowMs);
bool BmsSched_TaskDue(uint8_t taskId);

/**
 * @brief Update the execution period of a scheduled task without overflow.
 *
 * @param[in] taskId     Index in the initial period array.
 * @param[in] periodMs  New execution period in milliseconds.
 */
void BmsSched_SetTaskPeriod(uint8_t taskId, uint32_t periodMs);

/**
 * @brief Enable or disable a scheduled task.
 *
 * @param[in] taskId  Index in the initial period array.
 * @param[in] enabled  True to enable, false to suspend.
 */
void BmsSched_EnableTask(uint8_t taskId, bool enabled);

/**
 * @brief Advance the wrap-safe millisecond clock from the 48-bit RTC counter.
 *
 * @param[in] rtc8Us  Current 48-bit RTC counter value in 8 us ticks.
 *
 * @return Current wrap-safe millisecond timestamp.
 */
uint32_t BmsSched_UpdateTime(uint64_t rtc8Us);

/**
 * @brief Execute all enabled tasks whose period has elapsed at @p rtc8Us.
 *
 * @param[in] rtc8Us  Current 48-bit RTC counter value in 8 us ticks.
 *
 * @return Number of services run during this pass.
 */
uint8_t BmsSched_RunDue(uint64_t rtc8Us);

/**
 * @brief Compute milliseconds until the earliest enabled task becomes due.
 *
 * @param[in] lowPower  True when system is in low-power Sleep pacing.
 *
 * @return Clamped wake interval in milliseconds [BMS_SCHED_MIN_WAKE_MS .. BMS_SCHED_MAX_WAKE_MS].
 */
uint32_t BmsSched_NextWakeMs(bool lowPower);

/**
 * @brief Start the ClockP wake timer backed by the CC2340 internal RTC.
 *
 * @return true if the timer was constructed and started; false on failure.
 */
bool BmsSched_StartTimer(void);

/**
 * @brief Reprogram the wake timer interval when low-power state changes.
 *
 * @param[in] lowPower  True to use low-power ceiling, false for awake cadence.
 */
void BmsSched_SetLowPower(bool lowPower);

/**
 * @brief Query the current scheduler lifecycle state.
 *
 * @return Current BmsSched_State value.
 */
BmsSched_State BmsSched_GetState(void);

/**
 * @brief Return the latest wrap-safe millisecond timestamp maintained by the scheduler.
 *
 * @return Current scheduler time in milliseconds.
 */
uint32_t BmsSched_GetNowMs(void);

#ifdef __cplusplus
}
#endif

#endif /* BMS_SCHEDULER_H */
