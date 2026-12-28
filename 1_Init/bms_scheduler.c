/**
 * @file  bms_scheduler.c
 * @brief Cooperative bare-metal task scheduler backed by the CC2340 internal RTC.
 *
 * Uses wrap-safe unsigned modular subtraction for all task timing checks and
 * advances task timestamps without drift or catch-up bursts. Standby wake-up is
 * handled via a single ClockP timer (which programs CC2340 RTC channel 0 during
 * standby) posting a coalesced BLEAppUtil task callback.
 *
 *   ClockP timer (interrupt)                    BLE task
 *
 *   BmsSched_TimerIsr()                         BmsSched_DispatchInTask()
 *     dispatch still pending? -> nothing             |
 *     else post one call to the BLE task ----->  BmsSched_RunDue(): for each task in table order
 *                                                    now - lastRun >= period?  -> run it
 *                                                    |        lastRun += period (after a long pause: = now)
 *                                                BmsSched_NextWakeMs(): time to the next one, 20 ms .. 2 s
 *                                                    |
 *                                                BmsSched_ArmTimerMs(): the MCU sleeps until then
 *
 *   Why now - lastRun and never now >= next: the 32-bit millisecond counter wraps after 49.7 days.
 *   Example: lastRun = 0xFFFFFFF0, now = 0x00000054: now - lastRun = 0x64 = 100 ms, correct over the wrap.
 */
#include "1_Init/bms_scheduler.h"

#include <stddef.h>
#include <string.h>

#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/rtc.h)
/* clang-format on */
#include <ti/drivers/dpl/ClockP.h>
#include "ti/ble/app_util/framework/bleapputil_api.h"

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsSched_State sched_state = BMS_SCHED_STATE_UNINIT;
static BmsSched_Task sched_tasks[BMS_SCHED_MAX_TASKS];
static uint8_t sched_taskCount;
static uint64_t sched_rtcAnchor8Us;
static uint8_t sched_rtcRem8Us;
static uint32_t sched_nowMs;
static uint32_t sched_armedPeriodMs;
static bool sched_lowPower;

static ClockP_Struct sched_wakeClock;
static volatile bool sched_dispatchPending;

/*============================================================================*/
/*                             INTERNAL HELPERS                               */
/*============================================================================*/

/**
 * @brief Program the ClockP wake timer for @p periodMs without busy waiting.
 *
 * @param[in] periodMs  Target wake delay in milliseconds.
 */
static void BmsSched_ArmTimerMs(uint32_t periodMs)
{
    uint32_t tickUs;
    uint32_t ticks;
    ClockP_Handle clock;

    /* Only reprogram the hardware timer while the scheduler is actively running. */
    if (sched_state != BMS_SCHED_STATE_RUNNING)
    {
        return;
    }

    /* Convert target millisecond period into ClockP ticks (avoid div-by-zero). */
    tickUs = ClockP_getSystemTickPeriod();
    if (tickUs == 0u)
    {
        return;
    }

    /* Skip reprogramming ClockP when the already-armed wakeup delay matches. */
    if (periodMs == sched_armedPeriodMs)
    {
        return;
    }

    /* Cap milliseconds before multiplying by 1000 to prevent uint32 overflow. */
    if (periodMs > BMS_SCHED_MAX_WAKE_MS)
    {
        periodMs = BMS_SCHED_MAX_WAKE_MS;
    }

    /* Round up so wake-up never fires earlier than the earliest due task. */
    ticks = ((periodMs * 1000u) + (tickUs - 1u)) / tickUs;
    if (ticks == 0u)
    {
        ticks = 1u;
    }

    /* Reconfigure the single RTC-backed ClockP instance without busy waiting. */
    clock = ClockP_handle(&sched_wakeClock);
    ClockP_stop(clock);
    ClockP_setPeriod(clock, ticks);
    ClockP_setTimeout(clock, ticks);
    ClockP_start(clock);
    sched_armedPeriodMs = periodMs;
}

/**
 * @brief BLEAppUtil task-context trampoline: executes due scheduler tasks.
 *
 * @param[in] unused  Unused BLEAppUtil callback argument.
 */
static void BmsSched_DispatchInTask(char *unused)
{
    uint32_t nextWakeMs;

    (void)unused;

    /* Run every task due against the live 48-bit RTC hardware counter. */
    (void)BmsSched_RunDue(RTCGet48BitTime8Us());
    /* Adjust the RTC wakeup interval based on active vs. low-power mode. */
    nextWakeMs = BmsSched_NextWakeMs(sched_lowPower);
    BmsSched_ArmTimerMs(nextWakeMs);
    /* Allow the next ClockP ISR to post a new dispatch message. */
    sched_dispatchPending = false;
}

/**
 * @brief ClockP interrupt callback: posts one coalesced dispatch to the BLE task.
 *
 * @param[in] uArg  Unused ClockP argument.
 */
static void BmsSched_TimerIsr(uintptr_t uArg)
{
    (void)uArg;

    /* Coalesce multiple timer ticks if the BLE task has not drained the queue yet. */
    if (sched_dispatchPending == true)
    {
        return;
    }

    sched_dispatchPending = true;
    /* Defer task execution from ISR context into BLEAppUtil task context. */
    if (BLEAppUtil_invokeFunctionNoData(BmsSched_DispatchInTask) != SUCCESS)
    {
        sched_dispatchPending = false;
    }
}

/**
 * @brief Advance a single task's last-run timestamp safely without catch-up storms.
 *
 * @param[in,out] task     Task entry to update.
 * @param[in]     elapsed  Elapsed milliseconds since last run.
 * @param[in]     nowMs    Current scheduler millisecond timestamp.
 */
static void BmsSched_AdvanceTaskStamp(BmsSched_Task *task, uint32_t elapsed, uint32_t nowMs)
{
    uint32_t periodMs = (uint32_t)task->periodMs;

    /* Re-anchor after long sleep/stalls (>= 2 periods) to avoid catch-up bursts. */
    if ((periodMs == 0u) || (elapsed >= (2u * periodMs)))
    {
        task->lastRunMs = nowMs;
        return;
    }

    /* Step forward by exact period to preserve long-term phase stability. */
    task->lastRunMs += periodMs;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Initialize the scheduler state and anchor the internal 48-bit RTC timebase.
 */
void BmsSched_Init(uint64_t rtc8Us)
{
    /* Clear all registered cooperative task descriptors and scheduling timestamps. */
    (void)memset(sched_tasks, 0, sizeof(sched_tasks));
    sched_taskCount = 0u;
    /* Anchor modular 48-bit RTC delta tracker to current hardware tick. */
    sched_rtcAnchor8Us = rtc8Us & BMS_SCHED_RTC_MASK_48;
    sched_rtcRem8Us = 0u;
    sched_nowMs = 0u;
    sched_armedPeriodMs = 0u;
    sched_lowPower = false;
    sched_dispatchPending = false;
    /* Transition scheduler into READY state so tasks can be registered. */
    sched_state = BMS_SCHED_STATE_READY;
}

/**
 * @brief Register a cooperative task in the scheduler table.
 */
bool BmsSched_RegisterTask(BmsSched_TaskFn task, uint32_t periodMs, bool enabled, uint8_t *taskId)
{
    BmsSched_Task *entry;

    /* Reject invalid state, NULL callback, or exhausted static task table. */
    if ((sched_state == BMS_SCHED_STATE_UNINIT) || (task == NULL) || (sched_taskCount >= BMS_SCHED_MAX_TASKS))
    {
        return false;
    }

    /* Populate the next free slot and clamp 32-bit period into uint16_t range. */
    entry = &sched_tasks[sched_taskCount];
    entry->task = task;
    entry->periodMs = (periodMs > UINT16_MAX) ? UINT16_MAX : (uint16_t)periodMs;
    /* Offset initial stamp so periodic tasks start on schedule without immediate burst. */
    entry->lastRunMs = sched_nowMs;
    entry->enabled = enabled;

    /* Return assigned slot ID if caller wants runtime period/enable updates (e.g. BLE task). */
    if (taskId != NULL)
    {
        *taskId = sched_taskCount;
    }

    sched_taskCount++;
    return true;
}

/**
 * @brief Update the execution period of a registered task without overflow.
 */
void BmsSched_SetTaskPeriod(uint8_t taskId, uint32_t periodMs)
{
    if (taskId >= sched_taskCount)
    {
        return;
    }

    sched_tasks[taskId].periodMs = (periodMs > UINT16_MAX) ? UINT16_MAX : (uint16_t)periodMs;
}

/**
 * @brief Enable or disable a registered task.
 */
void BmsSched_EnableTask(uint8_t taskId, bool enabled)
{
    if (taskId >= sched_taskCount)
    {
        return;
    }

    sched_tasks[taskId].enabled = enabled;
}

/**
 * @brief Advance the wrap-safe millisecond clock from the 48-bit RTC counter.
 */
uint32_t BmsSched_UpdateTime(uint64_t rtc8Us)
{
    /* Compute wrap-safe elapsed 8-us RTC ticks inside the 48-bit hardware counter. */
    uint64_t masked8Us = rtc8Us & BMS_SCHED_RTC_MASK_48;
    uint64_t delta8Us = (masked8Us - sched_rtcAnchor8Us) & BMS_SCHED_RTC_MASK_48;
    /* Carry fractional sub-millisecond ticks forward so no time is lost over long runs. */
    uint64_t total8Us = delta8Us + (uint64_t)sched_rtcRem8Us;
    uint32_t deltaMs = (uint32_t)(total8Us / BMS_SCHED_RTC_TICKS_PER_MS);

    sched_rtcRem8Us = (uint8_t)(total8Us % BMS_SCHED_RTC_TICKS_PER_MS);
    sched_rtcAnchor8Us = masked8Us;
    sched_nowMs += deltaMs;

    return sched_nowMs;
}

/**
 * @brief Execute all enabled tasks whose period has elapsed at @p rtc8Us.
 */
uint8_t BmsSched_RunDue(uint64_t rtc8Us)
{
    uint32_t nowMs;
    uint8_t idx;
    uint8_t ran = 0u;

    if (sched_state == BMS_SCHED_STATE_UNINIT)
    {
        return 0u;
    }

    /* Advance millisecond clock once from the 48-bit RTC hardware reading. */
    nowMs = BmsSched_UpdateTime(rtc8Us);

    /* Walk registered slots in priority order and execute each task whose interval elapsed. */
    for (idx = 0u; idx < sched_taskCount; idx++)
    {
        BmsSched_Task *task = &sched_tasks[idx];
        uint32_t elapsedMs;

        if ((task->enabled == false) || (task->task == NULL))
        {
            continue;
        }

        /* Unsigned subtraction handles 49.7-day uint32_t wrap safely. */
        elapsedMs = nowMs - task->lastRunMs;
        if ((task->periodMs != 0u) && (elapsedMs < (uint32_t)task->periodMs))
        {
            continue;
        }

        /* Stamp before running so task execution time does not skew future periods. */
        BmsSched_AdvanceTaskStamp(task, elapsedMs, nowMs);
        task->task(nowMs);

        if (ran < UINT8_MAX)
        {
            ran++;
        }
    }

    return ran;
}

/**
 * @brief Compute milliseconds until the earliest enabled task becomes due.
 */
uint32_t BmsSched_NextWakeMs(bool lowPower)
{
    uint32_t bestMs = BMS_SCHED_MAX_WAKE_MS;
    uint8_t idx;

    /* In Sleep low power, stretch RTC wakeup to maximum 2000 ms standby interval. */
    if (lowPower == true)
    {
        return BMS_SCHED_MAX_WAKE_MS;
    }

    /* Scan every active task to find the smallest remaining milliseconds until next run. */
    for (idx = 0u; idx < sched_taskCount; idx++)
    {
        const BmsSched_Task *task = &sched_tasks[idx];
        uint32_t elapsedMs;
        uint32_t remainMs;

        if ((task->enabled == false) || (task->task == NULL))
        {
            continue;
        }

        /* Period 0 tasks run every pass, so clamp at minimum wake granularity. */
        if (task->periodMs == 0u)
        {
            return BMS_SCHED_MIN_WAKE_MS;
        }

        /* If any enabled task is already overdue, schedule minimum wakeup immediately. */
        elapsedMs = sched_nowMs - task->lastRunMs;
        if (elapsedMs >= (uint32_t)task->periodMs)
        {
            return BMS_SCHED_MIN_WAKE_MS;
        }

        remainMs = (uint32_t)task->periodMs - elapsedMs;
        if (remainMs < bestMs)
        {
            bestMs = remainMs;
        }
    }

    /* Enforce 20 ms lower bound so wakeups never thrash FreeRTOS task switching. */
    if (bestMs < BMS_SCHED_MIN_WAKE_MS)
    {
        return BMS_SCHED_MIN_WAKE_MS;
    }

    return bestMs;
}

/**
 * @brief Start the ClockP wake timer backed by the CC2340 internal RTC.
 */
bool BmsSched_StartTimer(void)
{
    ClockP_Params params;
    uint32_t tickUs;
    uint32_t initialMs;
    uint32_t ticks;

    /* Only construct ClockP once from READY state. */
    if (sched_state != BMS_SCHED_STATE_READY)
    {
        return (sched_state == BMS_SCHED_STATE_RUNNING);
    }

    /* Query DPL microsecond period for tick conversion (guard divide-by-zero). */
    tickUs = ClockP_getSystemTickPeriod();
    if (tickUs == 0u)
    {
        return false;
    }

    /* Compute initial wakeup period across registered tasks and round up in ticks. */
    initialMs = BmsSched_NextWakeMs(sched_lowPower);
    ticks = ((initialMs * 1000u) + (tickUs - 1u)) / tickUs;
    if (ticks == 0u)
    {
        ticks = 1u;
    }

    /* Initialize and start repeating ClockP timer (re-armed dynamically after each run). */
    ClockP_Params_init(&params);
    params.period = ticks;
    params.startFlag = true;

    if (ClockP_construct(&sched_wakeClock, BmsSched_TimerIsr, ticks, &params) == NULL)
    {
        return false;
    }

    sched_armedPeriodMs = initialMs;
    sched_state = BMS_SCHED_STATE_RUNNING;
    return true;
}

/**
 * @brief Reprogram the wake timer interval when low-power state changes.
 */
void BmsSched_SetLowPower(bool lowPower)
{
    uint32_t nextWakeMs;

    sched_lowPower = lowPower;
    nextWakeMs = BmsSched_NextWakeMs(lowPower);
    BmsSched_ArmTimerMs(nextWakeMs);
}

/**
 * @brief Query the current scheduler lifecycle state.
 */
BmsSched_State BmsSched_GetState(void)
{
    return sched_state;
}

/**
 * @brief Return the latest wrap-safe millisecond timestamp maintained by the scheduler.
 */
uint32_t BmsSched_GetNowMs(void)
{
    return sched_nowMs;
}
