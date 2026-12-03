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
#include "ti_drivers_config.h" /* CONFIG_WATCHDOG0 (basic_ble.syscfg) */

#include "2_AFE_Layer/bms_core.h"   /* uptime for the record */
#include "2_AFE_Layer/bq76952_sm.h" /* engine state: do not reset inside CONFIG_UPDATE */

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

/* Not cleared or loaded by the boot code (.TI.noinit, cc2340_freertos.cmd). */
__attribute__((section(".TI.noinit"))) static BmsRecovery_Record recovery_noinit;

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

uint32_t BmsRecovery_NowMs(void)
{
    return (uint32_t)(RTCGet48BitTime8Us() / 125u); /* 8 us ticks -> ms, low 32 bits wrap-safe */
}

void BmsRecovery_Boot(void)
{
    uint32_t reason = PMCTLGetResetReason();
    bool systemReset =
        (reason & (PMCTL_RSTSTA_SYSSRC_M | PMCTL_RSTSTA_RESETSRC_M)) == PMCTL_RESET_SYSTEM; /* Power_reset() */

    if (BmsRecovery_Valid(&recovery_noinit, systemReset) == true)
    {
        recovery_last = recovery_noinit;
    }
    else
    {
        recovery_last.source = BMS_RECOVERY_NONE; /* power-on, pin, watchdog, debugger: no record */
    }

    recovery_noinit.magic = 0u; /* taken once: a later reset without a record is not this one */
    recovery_noinit.source = BMS_RECOVERY_NONE;
}

const BmsRecovery_Record *BmsRecovery_Last(void)
{
    return &recovery_last;
}

void BmsRecovery_ResetNow(uint8_t source, uint8_t code, uint8_t sub)
{
    (void)HwiP_disable(); /* nothing else runs from here on */
    BmsRecovery_Fill(&recovery_noinit, source, code, sub, BmsCore_UptimeSeconds());
    Power_reset();

    for (;;) /* Power_reset does not return */
    {
    }
}

void BmsRecovery_Request(uint8_t source, uint8_t code, uint8_t sub)
{
    if (recovery_pending == true) /* the first reason is kept */
    {
        return;
    }

    recovery_source = source;
    recovery_code = code;
    recovery_sub = sub;
    recovery_requestMs = BmsRecovery_NowMs();
    recovery_pending = true;
}

void BmsRecovery_Service(void)
{
    uint8_t state;
    bool configuring;

    if (recovery_wdt != NULL) /* the BLE task ran: it is alive */
    {
        Watchdog_clear(recovery_wdt);
    }

    if (recovery_pending == false)
    {
        return;
    }

    /* Probe, config, verify or a back-off after a failed config pass: the AFE
     * may be inside CONFIG_UPDATE with its protections paused. Wait. */
    state = BmsAfe_EngineState();
    configuring = (state == (uint8_t)BMS_AFE_ST_CONFIG) || (state == (uint8_t)BMS_AFE_ST_VERIFY) ||
                  (state == (uint8_t)BMS_AFE_ST_BACKOFF);

    if (BmsRecovery_DeferDone(configuring, (uint32_t)(BmsRecovery_NowMs() - recovery_requestMs)) == true)
    {
        BmsRecovery_ResetNow(recovery_source, recovery_code, recovery_sub);
    }
}

bool BmsRecovery_StartWatchdog(void)
{
    Watchdog_Params params;

    if (recovery_wdt != NULL)
    {
        return true;
    }

    Watchdog_init();
    Watchdog_Params_init(&params);
    params.debugStallMode = Watchdog_DEBUG_STALL_ON; /* no reset while halted at a breakpoint */
    recovery_wdt = Watchdog_open(CONFIG_WATCHDOG0, &params);

    if (recovery_wdt == NULL)
    {
        return false;
    }

    /* 20 s: 60 awake service passes (333 ms) or 10 low-power passes (2 s). */
    (void)Watchdog_setReload(recovery_wdt, Watchdog_convertMsToTicks(recovery_wdt, BMS_RECOVERY_WDT_MS));

    return true;
}
