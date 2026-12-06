/**
 * @file  bms_scheduler.c
 * @brief Cooperative bare-metal task scheduler backed by the CC2340 internal RTC.
 *
 * Uses wrap-safe unsigned modular subtraction for all task timing checks and
 * advances task timestamps without drift or catch-up bursts. Standby wake-up is
 * handled via a single ClockP timer (which programs CC2340 RTC channel 0 during
 * standby) posting a coalesced BLEAppUtil task callback.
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

static BmsSched_State_t     BmsSched_eState = BMS_SCHED_STATE_UNINIT;
static BmsSched_TaskEntry_t BmsSched_astTasks[BMS_SCHED_MAX_TASKS];
static uint8_t              BmsSched_u8TaskCount;
static uint64_t             BmsSched_u64RtcAnchor8Us;
static uint8_t              BmsSched_u8RtcRem8Us;
static uint32_t             BmsSched_u32NowMs;
static uint32_t             BmsSched_u32ArmedPeriodMs;
static bool                 BmsSched_bLowPower;

static ClockP_Struct        BmsSched_stWakeClock;
static volatile bool        BmsSched_bDispatchPending;

/*============================================================================*/
/*                             INTERNAL HELPERS                               */
/*============================================================================*/

/**
 * @brief Program the ClockP wake timer for @p u32PeriodMs without busy waiting.
 *
 * @param[in] u32PeriodMs  Target wake delay in milliseconds.
 */
static void BmsSched_ArmTimerMs(uint32_t u32PeriodMs)
{
    uint32_t u32TickUs;
    uint32_t u32Ticks;
    ClockP_Handle hClock;

    /* Only reprogram the hardware timer while the scheduler is actively running. */
    if (BmsSched_eState != BMS_SCHED_STATE_RUNNING)
    {
        return;
    }

    /* Convert target millisecond period into ClockP ticks (avoid div-by-zero). */
    u32TickUs = ClockP_getSystemTickPeriod();
    if (u32TickUs == 0u)
    {
        return;
    }

    /* Skip reprogramming ClockP when the already-armed wakeup delay matches. */
    if (u32PeriodMs == BmsSched_u32ArmedPeriodMs)
    {
        return;
    }

    /* Cap milliseconds before multiplying by 1000 to prevent uint32 overflow. */
    if (u32PeriodMs > BMS_SCHED_MAX_WAKE_MS)
    {
        u32PeriodMs = BMS_SCHED_MAX_WAKE_MS;
    }

    /* Round up so wake-up never fires earlier than the earliest due task. */
    u32Ticks = ((u32PeriodMs * 1000u) + (u32TickUs - 1u)) / u32TickUs;
    if (u32Ticks == 0u)
    {
        u32Ticks = 1u;
    }

    /* Reconfigure the single RTC-backed ClockP instance without busy waiting. */
    hClock = ClockP_handle(&BmsSched_stWakeClock);
    ClockP_stop(hClock);
    ClockP_setPeriod(hClock, u32Ticks);
    ClockP_setTimeout(hClock, u32Ticks);
    ClockP_start(hClock);
    BmsSched_u32ArmedPeriodMs = u32PeriodMs;
}

/**
 * @brief BLEAppUtil task-context trampoline: executes due scheduler tasks.
 *
 * @param[in] pcUnused  Unused BLEAppUtil callback argument.
 */
static void BmsSched_DispatchInTask(char *pcUnused)
{
    uint32_t u32NextWakeMs;

    (void)pcUnused;

    /* Run every task due against the live 48-bit RTC hardware counter. */
    (void)BmsSched_RunDue(RTCGet48BitTime8Us());
    /* Adjust the RTC wakeup interval based on active vs. low-power mode. */
    u32NextWakeMs = BmsSched_NextWakeMs(BmsSched_bLowPower);
    BmsSched_ArmTimerMs(u32NextWakeMs);
    /* Allow the next ClockP ISR to post a new dispatch message. */
    BmsSched_bDispatchPending = false;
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
    if (BmsSched_bDispatchPending == true)
    {
        return;
    }

    BmsSched_bDispatchPending = true;
    /* Defer task execution from ISR context into BLEAppUtil task context. */
    if (BLEAppUtil_invokeFunctionNoData(BmsSched_DispatchInTask) != SUCCESS)
    {
        BmsSched_bDispatchPending = false;
    }
}

/**
 * @brief Advance a single task's last-run timestamp safely without catch-up storms.
 *
 * @param[in,out] pstTask     Task entry to update.
 * @param[in]     u32Elapsed  Elapsed milliseconds since last run.
 * @param[in]     u32NowMs    Current scheduler millisecond timestamp.
 */
static void BmsSched_AdvanceTaskStamp(BmsSched_TaskEntry_t *pstTask, uint32_t u32Elapsed, uint32_t u32NowMs)
{
    uint32_t u32PeriodMs = (uint32_t)pstTask->u16PeriodMs;

    /* Re-anchor after long sleep/stalls (>= 2 periods) to avoid catch-up bursts. */
    if ((u32PeriodMs == 0u) || (u32Elapsed >= (2u * u32PeriodMs)))
    {
        pstTask->u32LastRunMs = u32NowMs;
        return;
    }

    /* Step forward by exact period to preserve long-term phase stability. */
    pstTask->u32LastRunMs += u32PeriodMs;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Initialize the scheduler state and anchor the internal 48-bit RTC timebase.
 */
void BmsSched_Init(uint64_t u64Rtc8Us)
{
    /* Clear all registered cooperative task descriptors and scheduling timestamps. */
    (void)memset(BmsSched_astTasks, 0, sizeof(BmsSched_astTasks));
    BmsSched_u8TaskCount = 0u;
    /* Anchor modular 48-bit RTC delta tracker to current hardware tick. */
    BmsSched_u64RtcAnchor8Us = u64Rtc8Us & BMS_SCHED_RTC_MASK_48;
    BmsSched_u8RtcRem8Us = 0u;
    BmsSched_u32NowMs = 0u;
    BmsSched_u32ArmedPeriodMs = 0u;
    BmsSched_bLowPower = false;
    BmsSched_bDispatchPending = false;
    /* Transition scheduler into READY state so tasks can be registered. */
    BmsSched_eState = BMS_SCHED_STATE_READY;
}

/**
 * @brief Register a cooperative task in the scheduler table.
 */
bool BmsSched_RegisterTask(BmsSched_TaskFn_t pfnTask, uint32_t u32PeriodMs, bool bEnabled, uint8_t *pu8TaskId)
{
    BmsSched_TaskEntry_t *pstEntry;

    /* Reject invalid state, NULL callback, or exhausted static task table. */
    if ((BmsSched_eState == BMS_SCHED_STATE_UNINIT) || (pfnTask == NULL) ||
        (BmsSched_u8TaskCount >= BMS_SCHED_MAX_TASKS))
    {
        return false;
    }

    /* Populate the next free slot and clamp 32-bit period into uint16_t range. */
    pstEntry = &BmsSched_astTasks[BmsSched_u8TaskCount];
    pstEntry->pfnTask      = pfnTask;
    pstEntry->u16PeriodMs  = (u32PeriodMs > UINT16_MAX) ? UINT16_MAX : (uint16_t)u32PeriodMs;
    /* Offset initial stamp so periodic tasks start on schedule without immediate burst. */
    pstEntry->u32LastRunMs = BmsSched_u32NowMs;
    pstEntry->bEnabled     = bEnabled;

    /* Return assigned slot ID if caller wants runtime period/enable updates (e.g. BLE task). */
    if (pu8TaskId != NULL)
    {
        *pu8TaskId = BmsSched_u8TaskCount;
    }

    BmsSched_u8TaskCount++;
    return true;
}

/**
 * @brief Update the execution period of a registered task without overflow.
 */
void BmsSched_SetTaskPeriod(uint8_t u8TaskId, uint32_t u32PeriodMs)
{
    if (u8TaskId >= BmsSched_u8TaskCount)
    {
        return;
    }

    BmsSched_astTasks[u8TaskId].u16PeriodMs = (u32PeriodMs > UINT16_MAX) ? UINT16_MAX : (uint16_t)u32PeriodMs;
}

/**
 * @brief Enable or disable a registered task.
 */
void BmsSched_EnableTask(uint8_t u8TaskId, bool bEnabled)
{
    if (u8TaskId >= BmsSched_u8TaskCount)
    {
        return;
    }

    BmsSched_astTasks[u8TaskId].bEnabled = bEnabled;
}

/**
 * @brief Advance the wrap-safe millisecond clock from the 48-bit RTC counter.
 */
uint32_t BmsSched_UpdateTime(uint64_t u64Rtc8Us)
{
    /* Compute wrap-safe elapsed 8-us RTC ticks inside the 48-bit hardware counter. */
    uint64_t u64Masked8Us = u64Rtc8Us & BMS_SCHED_RTC_MASK_48;
    uint64_t u64Delta8Us  = (u64Masked8Us - BmsSched_u64RtcAnchor8Us) & BMS_SCHED_RTC_MASK_48;
    /* Carry fractional sub-millisecond ticks forward so no time is lost over long runs. */
    uint64_t u64Total8Us  = u64Delta8Us + (uint64_t)BmsSched_u8RtcRem8Us;
    uint32_t u32DeltaMs   = (uint32_t)(u64Total8Us / BMS_SCHED_RTC_TICKS_PER_MS);

    BmsSched_u8RtcRem8Us = (uint8_t)(u64Total8Us % BMS_SCHED_RTC_TICKS_PER_MS);
    BmsSched_u64RtcAnchor8Us = u64Masked8Us;
    BmsSched_u32NowMs += u32DeltaMs;

    return BmsSched_u32NowMs;
}

/**
 * @brief Execute all enabled tasks whose period has elapsed at @p u64Rtc8Us.
 */
uint8_t BmsSched_RunDue(uint64_t u64Rtc8Us)
{
    uint32_t u32NowMs;
    uint8_t u8Idx;
    uint8_t u8Ran = 0u;

    if (BmsSched_eState == BMS_SCHED_STATE_UNINIT)
    {
        return 0u;
    }

    /* Advance millisecond clock once from the 48-bit RTC hardware reading. */
    u32NowMs = BmsSched_UpdateTime(u64Rtc8Us);

    /* Walk registered slots in priority order and execute each task whose interval elapsed. */
    for (u8Idx = 0u; u8Idx < BmsSched_u8TaskCount; u8Idx++)
    {
        BmsSched_TaskEntry_t *pstTask = &BmsSched_astTasks[u8Idx];
        uint32_t u32ElapsedMs;

        if ((pstTask->bEnabled == false) || (pstTask->pfnTask == NULL))
        {
            continue;
        }

        /* Unsigned subtraction handles 49.7-day uint32_t wrap safely. */
        u32ElapsedMs = u32NowMs - pstTask->u32LastRunMs;
        if ((pstTask->u16PeriodMs != 0u) && (u32ElapsedMs < (uint32_t)pstTask->u16PeriodMs))
        {
            continue;
        }

        /* Stamp before running so task execution time does not skew future periods. */
        BmsSched_AdvanceTaskStamp(pstTask, u32ElapsedMs, u32NowMs);
        pstTask->pfnTask(u32NowMs);

        if (u8Ran < UINT8_MAX)
        {
            u8Ran++;
        }
    }

    return u8Ran;
}

/**
 * @brief Compute milliseconds until the earliest enabled task becomes due.
 */
uint32_t BmsSched_NextWakeMs(bool bLowPower)
{
    uint32_t u32BestMs = BMS_SCHED_MAX_WAKE_MS;
    uint8_t u8Idx;

    /* In Sleep low power, stretch RTC wakeup to maximum 2000 ms standby interval. */
    if (bLowPower == true)
    {
        return BMS_SCHED_MAX_WAKE_MS;
    }

    /* Scan every active task to find the smallest remaining milliseconds until next run. */
    for (u8Idx = 0u; u8Idx < BmsSched_u8TaskCount; u8Idx++)
    {
        const BmsSched_TaskEntry_t *pstTask = &BmsSched_astTasks[u8Idx];
        uint32_t u32ElapsedMs;
        uint32_t u32RemainMs;

        if ((pstTask->bEnabled == false) || (pstTask->pfnTask == NULL))
        {
            continue;
        }

        /* Period 0 tasks run every pass, so clamp at minimum wake granularity. */
        if (pstTask->u16PeriodMs == 0u)
        {
            return BMS_SCHED_MIN_WAKE_MS;
        }

        /* If any enabled task is already overdue, schedule minimum wakeup immediately. */
        u32ElapsedMs = BmsSched_u32NowMs - pstTask->u32LastRunMs;
        if (u32ElapsedMs >= (uint32_t)pstTask->u16PeriodMs)
        {
            return BMS_SCHED_MIN_WAKE_MS;
        }

        u32RemainMs = (uint32_t)pstTask->u16PeriodMs - u32ElapsedMs;
        if (u32RemainMs < u32BestMs)
        {
            u32BestMs = u32RemainMs;
        }
    }

    /* Enforce 20 ms lower bound so wakeups never thrash FreeRTOS task switching. */
    if (u32BestMs < BMS_SCHED_MIN_WAKE_MS)
    {
        return BMS_SCHED_MIN_WAKE_MS;
    }

    return u32BestMs;
}

/**
 * @brief Start the ClockP wake timer backed by the CC2340 internal RTC.
 */
bool BmsSched_StartTimer(void)
{
    ClockP_Params stParams;
    uint32_t u32TickUs;
    uint32_t u32InitialMs;
    uint32_t u32Ticks;

    /* Only construct ClockP once from READY state. */
    if (BmsSched_eState != BMS_SCHED_STATE_READY)
    {
        return (BmsSched_eState == BMS_SCHED_STATE_RUNNING);
    }

    /* Query DPL microsecond period for tick conversion (guard divide-by-zero). */
    u32TickUs = ClockP_getSystemTickPeriod();
    if (u32TickUs == 0u)
    {
        return false;
    }

    /* Compute initial wakeup period across registered tasks and round up in ticks. */
    u32InitialMs = BmsSched_NextWakeMs(BmsSched_bLowPower);
    u32Ticks = ((u32InitialMs * 1000u) + (u32TickUs - 1u)) / u32TickUs;
    if (u32Ticks == 0u)
    {
        u32Ticks = 1u;
    }

    /* Initialize and start repeating ClockP timer (re-armed dynamically after each run). */
    ClockP_Params_init(&stParams);
    stParams.period = u32Ticks;
    stParams.startFlag = true;

    if (ClockP_construct(&BmsSched_stWakeClock, BmsSched_TimerIsr, u32Ticks, &stParams) == NULL)
    {
        return false;
    }

    BmsSched_u32ArmedPeriodMs = u32InitialMs;
    BmsSched_eState = BMS_SCHED_STATE_RUNNING;
    return true;
}

/**
 * @brief Reprogram the wake timer interval when low-power state changes.
 */
void BmsSched_SetLowPower(bool bLowPower)
{
    uint32_t u32NextWakeMs;

    BmsSched_bLowPower = bLowPower;
    u32NextWakeMs = BmsSched_NextWakeMs(bLowPower);
    BmsSched_ArmTimerMs(u32NextWakeMs);
}

/**
 * @brief Query the current scheduler lifecycle state.
 */
BmsSched_State_t BmsSched_GetState(void)
{
    return BmsSched_eState;
}

/**
 * @brief Return the latest wrap-safe millisecond timestamp maintained by the scheduler.
 */
uint32_t BmsSched_GetNowMs(void)
{
    return BmsSched_u32NowMs;
}
