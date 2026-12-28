/* CC2340R5 watchdog. Only this file writes CKMD watchdog registers. */
#include "watchdog.h"
#include <stdbool.h>
#include <stdint.h>
#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/ckmd.h)
/* clang-format on */
#include <ti/drivers/dpl/HwiP.h>

#define LF_CLOCK_HZ  32768u
#define RELOAD_TICKS ((WATCHDOG_TIMEOUT_MS / 1000u) * LF_CLOCK_HZ)

_Static_assert(WATCHDOG_TIMEOUT_MS > 0 && WATCHDOG_TIMEOUT_MS % 1000u == 0,
               "Use a positive whole-second watchdog period");

/*Watchdog_Init()
       |
       v
reload(true)
       |
       v
Disable interrupts
       |
       v
Unlock watchdog
       |
       v
Configure debugger stall
       |
       v
Load 655360 ticks
       |
       v
Lock watchdog
       |
       v
Restore interrupts
       |
       v
Return*/

static void reload(bool starting)
{
    /* Restore the caller's interrupt state after the protected register writes. */
    uintptr_t key = HwiP_disable(); /*Disable interrupt temporarily*/

    /*Open the watchdog register to write to it*/
    CKMDUnlockWatchdog();

    if (starting)
    {
        CKMDSetWatchdogDebugConfig(true); /* Pause on a debugger halt. */
    }
    /*RELOAD_TICKS = (20000 / 1000) * 32768; use this formula to feed the time*/
    /*Set the watchdog timer  Time i.e seconds*/
    CKMDSetWatchdogCounter(RELOAD_TICKS);

    /*Once done lock the watchdog */
    CKMDLockWatchdog();
    /*Re-enable the interruppts*/
    HwiP_restore(key);
}

/*Feeds the watchdog during Init*/
void Watchdog_Init(void)
{
    reload(true);
}

/*Re-checkes and feeds the watchdog*/
void Watchdog_Feed(void)
{
    reload(false);
}
