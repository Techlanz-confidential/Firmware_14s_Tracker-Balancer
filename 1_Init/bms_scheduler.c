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
 *     else post one call to the BLE task ----->  BmsSched_RunDue() -> App_RunScheduledTasks()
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
/* Only timing is mutable. The execution order is visible in app_main.c. */
static uint32_t lastRunMs[BMS_SCHED_MAX_TASKS];
static uint16_t taskPeriodMs[BMS_SCHED_MAX_TASKS];
static bool taskEnabled[BMS_SCHED_MAX_TASKS];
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

/** Initialize once before starting the timer. All configured slots start enabled. */
bool BmsSched_Init(uint64_t rtc8Us, const uint16_t *periodsMs, uint8_t count)
{
    if ((periodsMs == NULL) || (count == 0u) || (count > BMS_SCHED_MAX_TASKS) ||
        (sched_state == BMS_SCHED_STATE_RUNNING))
    {
        return false;
    }
    sched_taskCount = count;
    for (uint8_t id = 0u; id < count; ++id)
    {
        lastRunMs[id] = 0u;
        taskPeriodMs[id] = periodsMs[id];
        taskEnabled[id] = true;
    }
    sched_rtcAnchor8Us = rtc8Us & BMS_SCHED_RTC_MASK_48;
    sched_rtcRem8Us = 0u;
    sched_nowMs = 0u;
    sched_armedPeriodMs = 0u;
    sched_lowPower = false;
    sched_dispatchPending = false;
    sched_state = BMS_SCHED_STATE_READY;
    return true;
}

/**
 * @brief Update the execution period of a scheduled task without overflow.
 */
void BmsSched_SetTaskPeriod(uint8_t taskId, uint32_t periodMs)
{
    if (taskId >= sched_taskCount)
    {
        return;
    }

    taskPeriodMs[taskId] = (periodMs > UINT16_MAX) ? UINT16_MAX : (uint16_t)periodMs;
}

/**
 * @brief Enable or disable a scheduled task.
 */
void BmsSched_EnableTask(uint8_t taskId, bool enabled)
{
    if (taskId >= sched_taskCount)
    {
        return;
    }

    taskEnabled[taskId] = enabled;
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

/** Check just before calling each service. Power sync can change the BLE
 * period in this very pass. Do not compute a list of due services up front. */
bool BmsSched_TaskDue(uint8_t id)
{
    if ((id >= sched_taskCount) || !taskEnabled[id])
    {
        return false;
    }

    const uint32_t elapsed = sched_nowMs - lastRunMs[id];
    const uint32_t interval = taskPeriodMs[id];
    if (elapsed < interval)
    {
        return false;
    }

    /* Stay in phase when slightly late. After a stall run once, never catch up in a burst. */
    lastRunMs[id] = (elapsed >= 2u * interval) ? sched_nowMs : lastRunMs[id] + interval;
    return true;
}

uint8_t BmsSched_RunDue(uint64_t rtc8Us)
{
    if (sched_state == BMS_SCHED_STATE_UNINIT)
    {
        return 0u;
    }
    return App_RunScheduledTasks(BmsSched_UpdateTime(rtc8Us));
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
        uint32_t elapsedMs;
        uint32_t remainMs;

        if (!taskEnabled[idx])
        {
            continue;
        }

        /* Period 0 tasks run every pass, so clamp at minimum wake granularity. */
        if (taskPeriodMs[idx] == 0u)
        {
            return BMS_SCHED_MIN_WAKE_MS;
        }

        /* If any enabled task is already overdue, schedule minimum wakeup immediately. */
        elapsedMs = sched_nowMs - lastRunMs[idx];
        if (elapsedMs >= (uint32_t)taskPeriodMs[idx])
        {
            return BMS_SCHED_MIN_WAKE_MS;
        }

        remainMs = (uint32_t)taskPeriodMs[idx] - elapsedMs;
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

    /* Compute initial wakeup period across scheduled tasks and round up in ticks. */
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
