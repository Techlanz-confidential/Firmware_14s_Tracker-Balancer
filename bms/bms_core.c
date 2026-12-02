/**
 * @file  bms_core.c
 * @brief 10 ms LGPTimer tick, one software interrupt, reading snapshot.
 * @see   bms_core.h
 */
#include "bms_core.h"

#include <stddef.h>
#include <string.h>

#include <ti/devices/DeviceFamily.h>
#include DeviceFamily_constructPath(inc/hw_types.h)
#include DeviceFamily_constructPath(inc/hw_memmap.h)
#include DeviceFamily_constructPath(inc/hw_systim.h)
#include <ti/drivers/dpl/SwiP.h>
#include <ti/drivers/timer/LGPTimerLPF3.h>
#include "ti_drivers_config.h"

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

/* LGPT clock 48 MHz / (1 + 47) = 1 MHz; 10 000 counts = 10 ms (16-bit timer). */
#define BMS_CORE_PRESCALER_DIV (47u)
#define BMS_CORE_TICK_COUNTS   (10000u - 1u)

/* Lowest software-interrupt priority, the same as TI's I2C driver: the I2C
 * driver finishes its own bookkeeping before the engine starts a transfer. */
#define BMS_CORE_SWI_PRIORITY  (0u)

#define BMS_CORE_READ_TRIES    (8u)

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static LGPTimerLPF3_Handle core_timer;
static SwiP_Struct core_swi;
static volatile bool core_connected;
static volatile uint32_t core_tick;
static volatile uint32_t core_peakSwiUs;

/* Seqlock: odd while the interrupt writes; a reader retries if it changed. */
static volatile uint32_t core_seq;
static BmsAfe_Reading core_snapshot;
static volatile bool core_haveReading;

/*============================================================================*/
/*                                 CONTEXTS                                   */
/*============================================================================*/

static void Core_Wake(void)
{
    SwiP_post(&core_swi);
}

/* LGPTimer interrupt: count and wake the software interrupt, nothing else. */
static void Core_TimerHwi(LGPTimerLPF3_Handle handle, LGPTimerLPF3_IntMask mask)
{
    (void)handle;

    if ((mask & LGPTimerLPF3_INT_TGT) != 0u)
    {
        core_tick++;
        SwiP_post(&core_swi);
    }
}

/* The BMS software interrupt: every engine step runs here, one at a time. */
static void Core_Swi(uintptr_t arg0, uintptr_t arg1)
{
    uint32_t start = HWREG(SYSTIM_BASE + SYSTIM_O_TIME1U);
    uint32_t elapsed;

    (void)arg0;
    (void)arg1;

    if (BmsAfe_Step(core_tick) == true)
    {
        core_seq++;
        core_snapshot = *BmsAfe_Latest();
        BmsModels_Step(core_snapshot.channelMv, core_snapshot.cellMap, core_tick,
                       core_connected, &core_snapshot.model);
        core_seq++;
        core_haveReading = true;
    }

    elapsed = HWREG(SYSTIM_BASE + SYSTIM_O_TIME1U) - start;
    if (elapsed > core_peakSwiUs)
    {
        core_peakSwiUs = elapsed;
    }
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

bool BmsCore_Start(const BmsThresholds *thresholds)
{
    SwiP_Params swiParams;
    LGPTimerLPF3_Params timerParams;

    if (core_timer != NULL)
    {
        return true;
    }

    SwiP_Params_init(&swiParams);
    swiParams.priority = BMS_CORE_SWI_PRIORITY;

    if (SwiP_construct(&core_swi, Core_Swi, &swiParams) == NULL)
    {
        return false;
    }

    LGPTimerLPF3_Params_init(&timerParams);
    timerParams.hwiCallbackFxn = Core_TimerHwi;
    timerParams.prescalerDiv = BMS_CORE_PRESCALER_DIV;

    core_timer = LGPTimerLPF3_open(CONFIG_LGPT_BMS, &timerParams);

    if (core_timer == NULL)
    {
        SwiP_destruct(&core_swi);
        return false;
    }

    BmsAfe_SetWakeFn(Core_Wake);
    (void)BmsAfe_Open(CONFIG_I2C_BMS, thresholds); /* a failed open is retried via recovery */

    LGPTimerLPF3_setInitialCounterTarget(core_timer, BMS_CORE_TICK_COUNTS, true);
    LGPTimerLPF3_enableInterrupt(core_timer, LGPTimerLPF3_INT_TGT);
    LGPTimerLPF3_start(core_timer, LGPTimerLPF3_CTL_MODE_UP_PER);

    return true;
}

bool BmsCore_GetReading(BmsAfe_Reading *out)
{
    uint32_t before;
    uint8_t tries;

    if ((out == NULL) || (core_haveReading == false))
    {
        return false;
    }

    for (tries = 0u; tries < BMS_CORE_READ_TRIES; tries++)
    {
        before = core_seq;

        if ((before & 1u) == 0u)
        {
            *out = core_snapshot;

            if (core_seq == before)
            {
                return true;
            }
        }
    }

    return false; /* the interrupt kept writing; the caller tries next time */
}

bool BmsCore_IsRunning(void)
{
    return core_timer != NULL;
}

uint32_t BmsCore_UptimeMs(void)
{
    return core_tick * BMS_CORE_TICK_MS;
}

uint32_t BmsCore_PeakSwiUs(void)
{
    return core_peakSwiUs;
}

void BmsCore_ServiceFromTask(void)
{
    if (BmsAfe_NeedsRecovery() == true)
    {
        BmsAfe_Recover();
        SwiP_post(&core_swi); /* let the engine continue at once */
    }
}

void BmsCore_SetConnected(bool connected)
{
    core_connected = connected;
}
