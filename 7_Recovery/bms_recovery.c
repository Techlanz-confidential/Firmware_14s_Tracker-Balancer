/**
 * @file  bms_recovery.c
 * @brief Reset record, deliberate resets and the hardware watchdog (bms_recovery.h).
 */
#include "bms_recovery.h"

#include <stddef.h>

#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/pmctl.h)
#include DeviceFamily_constructPath(driverlib/rtc.h)
/* clang-format on */
#include <ti/drivers/Power.h>    /* Power_reset: PMCTLResetSystem, next boot reads PMCTL_RESET_SYSTEM */
#include <ti/drivers/Watchdog.h> /* LPF3: LFCLK, runs in standby, cannot be stopped once open */
#include <ti/drivers/dpl/HwiP.h>
#include "ti_drivers_config.h" /* CONFIG_WATCHDOG0 (IBIS_Trkr_Main.syscfg) */

#include "2_AFE_Layer/bms_core.h"   /* uptime for the record */
#include "2_AFE_Layer/bq76952_sm.h" /* engine state: do not reset inside CONFIG_UPDATE */

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

/* Not cleared or loaded by the boot code (.TI.noinit, cc2340_freertos.cmd). */
/* One variable: the compiler merges two into a section that is loaded after all. */
__attribute__((section(".TI.noinit"))) static struct
{
    BmsRecovery_Record record;
    BmsRecovery_Clock  clock; /* the board clock of the last second, for a reset that keeps the RAM */
} recovery_noinit;

static uint32_t recovery_clock;          /* Unix time taken over from before the reset, or 0 */
static BmsRecovery_Record recovery_last; /* previous run's reason (source NONE if none)   */
static Watchdog_Handle recovery_wdt;     /* NULL until started                            */
static bool recovery_pending;            /* a deliberate reset waits for the AFE engine   */
static uint8_t recovery_source;          /* what it is for                                */
static uint8_t recovery_code;
static uint8_t recovery_sub;
static uint32_t recovery_requestMs; /* when it was asked for                         */

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Read current 48-bit CC2340 hardware RTC timestamp converted to wrapping 32-bit milliseconds.
 *
 * @return Milliseconds since boot (wraps every 49.7 days; always compare with modular subtraction).
 */
uint32_t BmsRecovery_NowMs(void)
{
    /* Divide 8-us RTC hardware ticks by 125 to obtain milliseconds independent of BMS SwiP. */
    return (uint32_t)(RTCGet48BitTime8Us() / 125u); /* 8 us ticks -> ms, low 32 bits wrap-safe */
}

/**
 * @brief Latch the pre-reset BmsRecovery_Record from .TI.noinit on boot before any new fault occurs.
 */
void BmsRecovery_Boot(void)
{
    /* Read PMCTL reset status register to verify whether boot followed a firmware system reset. */
    uint32_t reason = PMCTLGetResetReason();
    bool systemReset =
        (reason & (PMCTL_RSTSTA_SYSSRC_M | PMCTL_RSTSTA_RESETSRC_M)) == PMCTL_RESET_SYSTEM; /* Power_reset() */

    /* Only trust recovery_noinit when PMCTL confirms Power_reset() and CRC/magic both validate. */
    if (BmsRecovery_Valid(&recovery_noinit.record, systemReset) == true)
    {
        recovery_last = recovery_noinit.record;
    }
    else
    {
        /* POR, debugger, pin, or watchdog reset leaves random SRAM; report NONE. */
        recovery_last.source = BMS_RECOVERY_NONE; /* power-on, pin, watchdog, debugger: no record */
    }

    recovery_clock = BmsRecovery_ClockAfter(
        &recovery_noinit.clock,
        ((reason & PMCTL_RSTSTA_RESETSRC_M) == PMCTL_RSTSTA_RESETSRC_SYSRESET) &&
            ((reason & PMCTL_RSTSTA_SYSSRC_M) != PMCTL_RSTSTA_SYSSRC_SWDRSTEV),
        (reason & (PMCTL_RSTSTA_SYSSRC_M | PMCTL_RSTSTA_RESETSRC_M)) == PMCTL_RESET_WATCHDOG);
    recovery_noinit.clock.magic = 0u;

    /* Clear .TI.noinit sentinel immediately so subsequent hardware resets never replay stale data. */
    recovery_noinit.record.magic = 0u; /* taken once: a later reset without a record is not this one */
    recovery_noinit.record.source = BMS_RECOVERY_NONE;
}

void BmsRecovery_KeepClock(uint64_t epoch)
{
    BmsRecovery_FillClock(&recovery_noinit.clock, (epoch > UINT32_MAX) ? 0u : (uint32_t)epoch);
}

uint32_t BmsRecovery_KeptClock(void)
{
    return recovery_clock;
}

/**
 * @brief Expose read-only pointer to the previous boot's validated self-reset record.
 *
 * @return Pointer to static recovery_last (source == BMS_RECOVERY_NONE when none stored).
 */
const BmsRecovery_Record *BmsRecovery_Last(void)
{
    return &recovery_last;
}

/**
 * @brief Store reason in .TI.noinit and execute an immediate Power_reset() from any context.
 *
 * @param[in] source  Reset policy source ID (BMS_RECOVERY_STACK_ASSERT / LINK_WEDGED / STARTUP).
 * @param[in] code    Module step or TI HAL assert cause byte.
 * @param[in] sub     Subcause byte or last BLE status code.
 */
void BmsRecovery_ResetNow(uint8_t source, uint8_t code, uint8_t sub)
{
    /* Mask all interrupts so neither BLE nor SWI modifies state while writing reset metadata. */
    (void)HwiP_disable(); /* nothing else runs from here on */
    /* Populate magic, source/code/sub, uptime minutes, and hash into uninitialized SRAM. */
    BmsRecovery_Fill(&recovery_noinit.record, source, code, sub, BmsCore_UptimeSeconds());
    /* Trigger hardware PMCTL system reset (does not return). */
    Power_reset();

    for (;;) /* Power_reset does not return */
    {
    }
}

/**
 * @brief Request a deferred system reset so the AFE can safely finish CONFIG_UPDATE first.
 *
 * @param[in] source  Reset reason category passed from app_main/bms_telemetry.
 * @param[in] code    Detail code or disconnect attempt count.
 * @param[in] sub     Diagnostic subcode or BLE error status.
 */
void BmsRecovery_Request(uint8_t source, uint8_t code, uint8_t sub)
{
    /* Keep the earliest pending reset trigger if multiple modules report errors. */
    if (recovery_pending == true) /* the first reason is kept */
    {
        return;
    }

    /* Latch reset metadata and start the 30 s max CONFIG_UPDATE deferral timer. */
    recovery_source = source;
    recovery_code = code;
    recovery_sub = sub;
    recovery_requestMs = BmsRecovery_NowMs();
    recovery_pending = true;
}

/**
 * @brief Clear hardware watchdog each scheduler pass and run any pending deferred reset safely.
 *
 * @param[in] beforeReset  Called right before such a reset (BLE task: may write flash).
 */
void BmsRecovery_Service(void (*beforeReset)(void))
{
    uint8_t state;
    bool configuring;

    /* Pet the 20 s LFCLK watchdog because the BLE task scheduler executed this pass. */
    if (recovery_wdt != NULL) /* the BLE task ran: it is alive */
    {
        Watchdog_clear(recovery_wdt);
    }

    /* Return immediately when no controlled MCU reset was requested. */
    if (recovery_pending == false)
    {
        return;
    }

    /* Probe, config, verify or a back-off after a failed config pass: the AFE
     * may be inside CONFIG_UPDATE with its protections paused. Wait. */
    state = BmsAfe_EngineState();
    configuring = (state == (uint8_t)BMS_AFE_ST_CONFIG) || (state == (uint8_t)BMS_AFE_ST_VERIFY) ||
                  (state == (uint8_t)BMS_AFE_ST_BACKOFF);

    /* Wait until AFE exits CONFIG_UPDATE, or force reset after BMS_RECOVERY_DEFER_MS (30 s). */
    if (BmsRecovery_DeferDone(configuring, (uint32_t)(BmsRecovery_NowMs() - recovery_requestMs)) == true)
    {
        if (beforeReset != NULL)
        {
            beforeReset();
        }
        BmsRecovery_ResetNow(recovery_source, recovery_code, recovery_sub);
    }
}

/**
 * @brief Open and arm the 20 s CC2340 hardware watchdog (runs on LFCLK even in standby).
 *
 * @return true if CONFIG_WATCHDOG0 opened cleanly; false if driver open failed.
 */
bool BmsRecovery_StartWatchdog(void)
{
    Watchdog_Params params;

    /* Guard against re-opening since LPF3 Watchdog cannot be stopped or reopened. */
    if (recovery_wdt != NULL)
    {
        return true;
    }

    Watchdog_init();
    Watchdog_Params_init(&params);
    /* Stall watchdog countdown while halted on a debugger breakpoint. */
    params.debugStallMode = Watchdog_DEBUG_STALL_ON; /* no reset while halted at a breakpoint */
    recovery_wdt = Watchdog_open(CONFIG_WATCHDOG0, &params);

    if (recovery_wdt == NULL)
    {
        return false;
    }

    /* Reload for 20 s (BMS_RECOVERY_WDT_MS): ~60 awake passes or 10 low-power passes. */
    (void)Watchdog_setReload(recovery_wdt, Watchdog_convertMsToTicks(recovery_wdt, BMS_RECOVERY_WDT_MS));

    return true;
}
