/* Private clock for the single BLE application task. */
#ifndef BMS_TELEMETRY_CLOCK_H
#define BMS_TELEMETRY_CLOCK_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <ti/drivers/dpl/ClockP.h>
#include "ti/ble/app_util/framework/bleapputil_api.h"

#define BMS_TLM_PERIOD_MS (333u)

/* Static storage is shared for the life of the single telemetry service. */
static ClockP_Struct bmsTlm_clock;
/* Set before posting from the interrupt; cleared when task service finishes or posting fails. */
static volatile bool bmsTlm_tickPending;
static void BmsTlm_Service(void);

/* Invoked in the BLE application task. Keep the gate closed through service
 * so a slow NVM or GATT operation cannot accumulate missed ticks. */
static void BmsTlm_Dispatch(char *unused)
{
    (void)unused;
    BmsTlm_Service();
    bmsTlm_tickPending = false;
}

/* ClockPLPF3 dispatches here in interrupt context. The TI no-data helper
 * allocates a single callback envelope and its ISR queue send never waits.
 * On failure the SDK frees the envelope and the next period can retry. */
static void BmsTlm_ClockTick(uintptr_t arg)
{
    (void)arg;
    if (!bmsTlm_tickPending)
    {
        bmsTlm_tickPending = true;
        if (BLEAppUtil_invokeFunctionNoData(BmsTlm_Dispatch) != SUCCESS)
        {
            bmsTlm_tickPending = false;
        }
    }
}

/* BLE task: a new period (333 ms awake, longer in low power). */
static inline void BmsTlm_SetClockPeriod(uint32_t periodMs)
{
    ClockP_Handle clock = ClockP_handle(&bmsTlm_clock);
    uint32_t tickUs = ClockP_getSystemTickPeriod();
    /* Round up to whole ClockP ticks so service never fires earlier than requested. */
    uint32_t ticks = (periodMs * 1000u + tickUs - 1u) / tickUs;

    ClockP_stop(clock);
    /* Reload interval for subsequent callbacks. */
    ClockP_setPeriod(clock, ticks);
    /* Initial interval on restart, including the first tick after a power-mode change. */
    ClockP_setTimeout(clock, ticks);
    ClockP_start(clock);
}

static bool BmsTlm_StartClock(void)
{
    ClockP_Params params;
    ClockP_Params_init(&params);
    uint32_t tickUs = ClockP_getSystemTickPeriod();
    /* ClockP takes ticks here. A Boolean periodic flag would reload after one tick. */
    params.period = (BMS_TLM_PERIOD_MS * 1000u + tickUs - 1u) / tickUs;
    params.startFlag = true;
    return ClockP_construct(&bmsTlm_clock, BmsTlm_ClockTick, params.period, &params) != NULL;
}

#endif
