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
#include <ti/drivers/GPIO.h>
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
static volatile uint8_t core_tickWraps;
static volatile uint32_t core_alertEdges;
static volatile uint16_t core_buttonSeconds;
static uint32_t core_buttonChangeTick, core_pressedTick;
static bool core_rawPressed, core_pressed;

static void Core_AlertEdge(uint_least8_t index)
{
    (void)index;
    if (core_alertEdges < UINT32_MAX) core_alertEdges++;
}

static void Core_SampleButton(uint32_t tick)
{
    bool pressed = GPIO_read(CONFIG_GPIO_PUSH_IN) == 0u;
    if (pressed != core_rawPressed)
    {
        core_rawPressed = pressed;
        core_buttonChangeTick = tick;
    }
    if (pressed != core_pressed && tick - core_buttonChangeTick >= 3u)
    {
        core_pressed = pressed;
        core_pressedTick = core_buttonChangeTick;
    }
    if (!core_pressed) core_buttonSeconds = 0;
    else if (core_buttonSeconds < UINT16_MAX)
    {
        uint32_t seconds = (tick - core_pressedTick) / 100u;
        core_buttonSeconds = seconds > UINT16_MAX ? UINT16_MAX : (uint16_t)seconds;
    }
}

static volatile uint32_t core_peakSwiUs;

/* Seqlock: odd while the interrupt writes; a reader retries if it changed. */
static volatile uint32_t core_seq;
static BmsModel_Result core_model;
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
        if (core_tick == 0u && core_tickWraps < 100u) core_tickWraps++;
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

    Core_SampleButton(core_tick);
    core_seq++;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    if (BmsAfe_Step(core_tick) == true)
    {
        const BmsAfe_Reading *sample = BmsAfe_Latest();
        BmsModels_Step(sample->channelMv, sample->cellMap, core_tick,
                       core_connected, core_buttonSeconds, &core_model);
        core_haveReading = true;
    }

    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    core_seq++;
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

    GPIO_setCallback(CONFIG_GPIO_ALERT_IN, Core_AlertEdge);
    GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
    GPIO_enableInt(CONFIG_GPIO_ALERT_IN);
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
            __atomic_signal_fence(__ATOMIC_SEQ_CST);
            *out = *BmsAfe_Latest();
            out->model = core_model;
            __atomic_signal_fence(__ATOMIC_SEQ_CST);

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

uint32_t BmsCore_UptimeSeconds(void)
{
    /* Only the timer interrupt writes this pair. Retry if it crossed a wrap. */
    uint8_t wraps;
    uint32_t ticks;
    do {
        wraps = core_tickWraps;
        ticks = core_tick;
    } while (wraps != core_tickWraps);
    if (wraps >= 100u) return UINT32_MAX;
    return (uint32_t)((((uint64_t)wraps << 32) | ticks) / (1000u / BMS_CORE_TICK_MS));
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

uint32_t BmsCore_AlertEdges(void)
{
    return core_alertEdges;
}

uint16_t BmsCore_ButtonSeconds(void)
{
    return core_buttonSeconds;
}
