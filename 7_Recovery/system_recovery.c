/*
 * System recovery on the CC2340. Start reading here, then follow the functions below.
 *
 * main()
 *   |
 *   +--> SystemRecovery_Init()        Consume saved time and the one-shot retry marker.
 *   |
 *   +--> appMain() -> BLE stack ready
 *                       |
 *                       +--> GetSavedClock() -> restore the application clock
 *                       +--> StartWatchdog() -> Watchdog_Init() in watchdog.c
 *                       +--> Start periodic services in the BLE application task
 *                                   |
 *                  +----------------+-----------------+
 *                  |                                  |
 *           300 ms awake                        1000 ms awake
 *                  |                                  |
 *           SystemRecovery_Process()             SystemRecovery_SaveClock()
 *                  |                                  |
 *           Watchdog_Feed()                     Store Unix seconds in SRAM
 *                  |
 *           Handle any pending reset (see the second diagram below).
 *
 * In low power the scheduler wakes every 2 s. If the BLE task stops running,
 * the independent 20 s hardware watchdog can reset the MCU without a callback.
 */
#include "system_recovery.h"
#include "watchdog.h"
#include "2_AFE_Layer/bq76952_sm.h"
#include <stddef.h>
#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/pmctl.h)
#include DeviceFamily_constructPath(driverlib/rtc.h)
/* clang-format on */
#include <ti/drivers/Power.h>
#include <ti/drivers/dpl/HwiP.h>

#define LINK_FAILURE_TIMEOUT_MS 70000u
#define RESET_DEFER_TIMEOUT_MS  30000u
#define MAX_DISCONNECT_ATTEMPTS 3u
#define STARTUP_RETRY_MARKER    0x52545259u
#define CLOCK_MAGIC             0xB5E7C0DEu
#define CLOCK_CHECK_SEED        0xC3C33C3Cu
#define CLOCK_CHECK_MULTIPLIER  2654435761u

typedef struct
{
    uint32_t magic;
    uint32_t epoch;
    uint32_t check;
} SavedClock;

typedef struct
{
    volatile uint32_t retryMarker;
    uint32_t reserved[2]; /* Older firmware expects the clock at 0x2000700C. */
    SavedClock clock;
} RetainedData;

_Static_assert(offsetof(RetainedData, clock) == 12u, "clock offset changed");
_Static_assert(sizeof(RetainedData) == 24u, "retained layout changed");

/* Startup skips this block. Validate its contents before trusting them. */
__attribute__((section(".TI.noinit"))) static RetainedData retained;

/* Ordinary RAM. These variables start at zero on each boot. */
static uint32_t savedEpoch;
static bool mayRetry;
static bool watchdogStarted;
static bool resetPending;
static bool retryStartup;
static uint32_t requestTimeMs;

/* Private helpers are defined below the public flow. */
static bool canRetry(bool systemReset, uint32_t marker);
static uint32_t clockAfter(const SavedClock *clock, bool shortReset, bool watchdog);
static void fillClock(SavedClock *clock, uint32_t epoch);
static bool deferDone(bool busy, uint32_t elapsedMs);

/* 1. Boot. Only a deliberate system reset can consume a startup retry. */
void SystemRecovery_Init(void)
{
    uint32_t reason = PMCTLGetResetReason();
    uint32_t reset = reason & (PMCTL_RSTSTA_SYSSRC_M | PMCTL_RSTSTA_RESETSRC_M);
    bool shortReset = (reason & PMCTL_RSTSTA_RESETSRC_M) == PMCTL_RSTSTA_RESETSRC_SYSRESET &&
                      (reason & PMCTL_RSTSTA_SYSSRC_M) != PMCTL_RSTSTA_SYSSRC_SWDRSTEV;

    mayRetry = canRetry(reset == PMCTL_RESET_SYSTEM, retained.retryMarker);
    retained.retryMarker = 0u;

    savedEpoch = clockAfter(&retained.clock, shortReset, reset == PMCTL_RESET_WATCHDOG);
    retained.clock.magic = 0u; /* Do not reuse an old timestamp on another reset. */
}

bool SystemRecovery_CanRetryStartup(void)
{
    return mayRetry;
}

/* 2. Start once. The flag records that Watchdog_Init returned. */
bool SystemRecovery_StartWatchdog(void)
{
    if (!watchdogStarted)
    {
        Watchdog_Init();
        watchdogStarted = true;
    }
    return watchdogStarted;
}

/* 3. Timeouts use RTC ticks. The saved calendar clock uses Unix seconds. */
uint32_t SystemRecovery_GetTimeMs(void)
{
    return (uint32_t)(RTCGet48BitTime8Us() / 125u); /* 125 x 8 us = 1 ms */
}

void SystemRecovery_SaveClock(uint64_t epoch)
{
    uint32_t seconds = (epoch > UINT32_MAX) ? 0u : (uint32_t)epoch;
    fillClock(&retained.clock, seconds);
}

uint32_t SystemRecovery_GetSavedClock(void)
{
    return savedEpoch;
}

/* 4. BLE checks this before requesting recovery of a stalled connection. */
bool SystemRecovery_LinkWedged(bool connected, uint32_t refusedMs, uint8_t disconnectTries)
{
    return connected && refusedMs >= LINK_FAILURE_TIMEOUT_MS && disconnectTries >= MAX_DISCONNECT_ATTEMPTS;
}

/* Remember the first request. Later requests must not restart the 30 s wait. */
void SystemRecovery_RequestReset(bool startupRetry)
{
    if (resetPending)
    {
        return;
    }
    requestTimeMs = SystemRecovery_GetTimeMs();
    retryStartup = startupRetry;
    resetPending = true;
}

/*
 * 5. One pass in the BLE task
 *
 *   Feed watchdog if started
 *           |
 *   Reset pending? -------- no ---> Return to scheduler
 *           | yes
 *   Read AFE state and elapsed time
 *           |
 *   Busy AND under 30 s? -- yes --> Return and check again on the next pass
 *           | no
 *   Call beforeReset() if supplied, so pending fault data can be saved
 *           |
 *   ResetNow(retryStartup) -------> MCU restarts
 *
 * beforeReset is a function pointer. The caller passes BmsTelemetry_SaveBeforeReset
 * without parentheses, so it runs here only when a controlled reset is due.
 */
void SystemRecovery_Process(void (*beforeReset)(void))
{
    if (watchdogStarted)
    {
        Watchdog_Feed();
    }
    if (!resetPending)
    {
        return;
    }

    uint8_t state = BmsAfe_EngineState();
    bool busy = state == BMS_AFE_ST_CONFIG || state == BMS_AFE_ST_VERIFY || state == BMS_AFE_ST_BACKOFF;
    uint32_t elapsedMs = SystemRecovery_GetTimeMs() - requestTimeMs;
    if (!deferDone(busy, elapsedMs))
    {
        return;
    }

    if (beforeReset != NULL)
    {
        beforeReset();
    }
    SystemRecovery_ResetNow(retryStartup);
}

/* 6. Fatal errors can call this directly, bypassing the wait and callback. */
void SystemRecovery_ResetNow(bool startupRetry)
{
    (void)HwiP_disable();

    retained.retryMarker = startupRetry ? STARTUP_RETRY_MARKER : 0u;

    Power_reset();

    for (;;)
    {
    } /* Never resume application work if Power_reset returns. */
}

/* Private decisions and retained-clock format. */
static bool canRetry(bool systemReset, uint32_t marker)
{
    return !systemReset || marker != STARTUP_RETRY_MARKER;
}

static bool deferDone(bool busy, uint32_t elapsedMs)
{
    return !busy || elapsedMs >= RESET_DEFER_TIMEOUT_MS;
}

static uint32_t clockCheck(uint32_t epoch)
{
    return (epoch ^ CLOCK_CHECK_SEED) * CLOCK_CHECK_MULTIPLIER;
}

static void fillClock(SavedClock *clock, uint32_t epoch)
{
    /* Clear validity first. Compiler barriers keep the final marker after the data. */
    clock->magic = 0u;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    clock->epoch = epoch;
    clock->check = clockCheck(epoch);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    clock->magic = (epoch != 0u) ? CLOCK_MAGIC : 0u;
}

static uint32_t clockAfter(const SavedClock *clock, bool shortReset, bool watchdog)
{
    if (!shortReset || clock->magic != CLOCK_MAGIC || clock->epoch == 0u || clock->check != clockCheck(clock->epoch))
    {
        return 0u; /* Wait for the app to synchronize the date and time. */
    }

    /* Estimate time lost while the watchdog counted down after the last feed. */
    return clock->epoch + (watchdog ? WATCHDOG_TIMEOUT_MS / 1000u : 0u);
}
