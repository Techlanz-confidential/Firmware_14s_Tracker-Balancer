/**
 * @file  bms_core.c
 * @brief 10 ms tick, one software interrupt, reading snapshot.
 *
 * The tick is a TI ClockP periodic timer, so the MCU can enter standby
 * between ticks: ClockP runs on the SysTimer while awake, and before standby
 * the Power driver arms RTC channel 0 (low-frequency clock, kept running in
 * standby) for the soonest SysTimer deadline (PowerCC23X0.c, PowerLPF3_sleep).
 * The RTC itself is not used here: its interrupt is shared with the Power
 * driver, whose ISR clears every RTC event.
 *
 * Low power (state chart in Sleep, no central connected): between the AFE's
 * 5 s readings the engine has nothing to do, so the 10 ms ClockP is turned
 * into a one-shot timeout at the next reading and the MCU stays in standby
 * until then. Any engine work, a BLE task request (it posts the SWI) or a SW1
 * edge (GPIO standby wake-up, TI default for inputs) brings the 10 ms tick
 * back. The tick count comes from ClockP's 64-bit system time, so it stays
 * exact however long the MCU slept. Clock changes are made in the SWI only.
 * @see   bms_core.h
 */
#include "bms_core.h"

#include <stddef.h>
#include <string.h>

#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(inc/hw_types.h)
#include DeviceFamily_constructPath(inc/hw_memmap.h)
#include DeviceFamily_constructPath(inc/hw_systim.h)
/* clang-format on */
#include <ti/drivers/GPIO.h>
#include <ti/drivers/dpl/ClockP.h>
#include <ti/drivers/dpl/HwiP.h>
#include <ti/drivers/dpl/SwiP.h>
#include "ti_drivers_config.h"

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

#define BMS_CORE_TICK_US (BMS_CORE_TICK_MS * 1000u)

/* Lowest software-interrupt priority, the same as TI's I2C driver: the I2C
 * driver finishes its own bookkeeping before the engine starts a transfer. */
#define BMS_CORE_SWI_PRIORITY (0u)

#define BMS_CORE_READ_TRIES (8u)
#define BMS_CORE_MIN_WAIT   (3u) /* only wait out gaps of 30 ms or more */

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static ClockP_Struct core_clock;
static bool core_running;
static uint32_t core_clockPeriod;       /* ClockP ticks per 10 ms */
static uint64_t core_startTicks;        /* ClockP system ticks at start */
static bool core_waiting;               /* one-shot to the next reading armed */
static bool core_lowPowerWanted;        /* last request given to the engine */
static volatile uint32_t core_waits;    /* one-shot waits armed (diagnostics) */
static GPIO_PinConfig core_alertConfig; /* ALERT's SysConfig setting, restored on waking */
static bool core_alertParked;           /* ALERT pin off while in low power */
static SwiP_Struct core_swi;
static volatile bool core_connected;
static volatile uint32_t core_tick;
static volatile uint8_t core_tickWraps;
static volatile uint32_t core_alertEdges;
static volatile uint16_t core_buttonSeconds;
static volatile uint32_t core_buttonPresses; /* debounced presses since start */
static uint32_t core_buttonChangeTick, core_pressedTick;
static bool core_rawPressed, core_pressed;

/* ALERT falling edge (AFE alarm: a new safety or permanent-fail flag), awake only. */
static void Core_AlertEdge(uint_least8_t index)
{
    (void)index;

    if (core_alertEdges < UINT32_MAX)
    {
        core_alertEdges++;
    }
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

        if ((pressed == true) && (core_buttonPresses < UINT32_MAX))
        {
            core_buttonPresses++;
        }
    }

    if (!core_pressed)
    {
        core_buttonSeconds = 0;
    }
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

/* SW1 falling edge: wake the SWI (it samples the button on the 10 ms tick). */
static void Core_ButtonEdge(uint_least8_t index)
{
    (void)index;
    SwiP_post(&core_swi);
}

/* 10 ms ticks from the 64-bit ClockP system time (exact across standby). */
static void Core_Advance(void)
{
    uint64_t elapsed = (ClockP_getSystemTicks64() - core_startTicks) / core_clockPeriod;
    uintptr_t key = HwiP_disable();

    core_tick = (uint32_t)elapsed;
    core_tickWraps = (uint8_t)(((elapsed >> 32) > 100u) ? 100u : (elapsed >> 32));
    HwiP_restore(key);
}

/* ClockP callback (the ClockP interrupt): update the tick and wake the SWI.
 * The clock itself is only reprogrammed in the SWI, never in here. */
static void Core_Tick(uintptr_t arg)
{
    (void)arg;

    Core_Advance();
    SwiP_post(&core_swi);
}

static void Core_Periodic(void)
{
    ClockP_Handle clock = ClockP_handle(&core_clock);

    if ((core_waiting == false) && (ClockP_isActive(clock) == true))
    {
        return;
    }

    ClockP_stop(clock);
    ClockP_setPeriod(clock, core_clockPeriod);
    ClockP_setTimeout(clock, core_clockPeriod);
    ClockP_start(clock);
    core_waiting = false;
}

static void Core_WaitTicks(uint32_t ticks)
{
    ClockP_Handle clock = ClockP_handle(&core_clock);

    ClockP_stop(clock);
    ClockP_setPeriod(clock, 0u); /* one-shot */
    ClockP_setTimeout(clock, ticks * core_clockPeriod);
    ClockP_start(clock);
    core_waiting = true;
    core_waits++;
}

/*
 * ALERT is not used in low power: the 5 s readings see any fault, and the AFE
 * protects by itself. Parked (interrupt off, input buffer off, no pull) it
 * cannot wake the MCU (TI enables standby wake-up on input pins) and its
 * pull-up draws nothing while the AFE holds ALERT low. Restored on waking.
 */
static void Core_ParkAlert(bool park)
{
    if (park == core_alertParked)
    {
        return;
    }

    if (park == true)
    {
        GPIO_disableInt(CONFIG_GPIO_ALERT_IN);
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, GPIO_CFG_NO_DIR);
    }
    else
    {
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, core_alertConfig);
        GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
        GPIO_enableInt(CONFIG_GPIO_ALERT_IN);
    }

    core_alertParked = park;
}

/* After each engine step: keep the 10 ms tick, or sleep to the next reading. */
static void Core_PlanClock(void)
{
    uint32_t idle = BmsAfe_IdleTicks(core_tick);
    bool buttonUp = (core_rawPressed == false) && (core_pressed == false);

    Core_ParkAlert(BmsAfe_LowPower());

    if ((BmsAfe_LowPower() == true) && (idle >= BMS_CORE_MIN_WAIT) && (buttonUp == true))
    {
        Core_WaitTicks(idle);
    }
    else
    {
        Core_Periodic();
    }
}

/* The BMS software interrupt: every engine step runs here, one at a time. */
static void Core_Swi(uintptr_t arg0, uintptr_t arg1)
{
    uint32_t start = HWREG(SYSTIM_BASE + SYSTIM_O_TIME1U);
    uint32_t elapsed;
    bool wanted;

    (void)arg0;
    (void)arg1;

    Core_Advance();
    Core_SampleButton(core_tick);
    core_seq++;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);

    if (BmsAfe_Step(core_tick) == true)
    {
        const BmsAfe_Reading *sample = BmsAfe_Latest();
        BmsModels_Step(sample->channelMv, sample->cellMap, core_tick,
                       (BmsAfe_LowPower() == true) ? BMS_CORE_LP_PERIOD_TICKS : BMS_CORE_PERIOD_TICKS, core_connected,
                       core_buttonSeconds, &core_model);
        core_haveReading = true;

        /* Chart in Sleep (wrapper reads its output) and no central: low power,
         * faults or not (user, 2026-12-03). Staying awake would drain a pack that
         * may already be undervoltage; the AFE's own protections work in SLEEP,
         * and the 5 s readings still log faults and flag them in advertising. */
        wanted = (BmsChart_InSleep() == true) && (core_connected == false);

        if (wanted != core_lowPowerWanted)
        {
            core_lowPowerWanted = wanted;
            BmsAfe_SetLowPower(wanted);
        }
    }

    /* A connection always ends low power at once (the chart follows at its next step). */
    if ((core_connected == true) && (core_lowPowerWanted == true))
    {
        core_lowPowerWanted = false;
        BmsAfe_SetLowPower(false);
    }

    Core_PlanClock();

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
    ClockP_Params clockParams;
    uint32_t tickUs;
    uint32_t period;

    if (core_running == true)
    {
        return true;
    }

    /* ClockP ticks of TickPeriod us; 10 ms must be a whole number of them. */
    tickUs = ClockP_getSystemTickPeriod();

    if ((tickUs == 0u) || ((BMS_CORE_TICK_US % tickUs) != 0u))
    {
        return false;
    }

    period = BMS_CORE_TICK_US / tickUs;
    core_clockPeriod = period;
    core_startTicks = ClockP_getSystemTicks64();

    SwiP_Params_init(&swiParams);
    swiParams.priority = BMS_CORE_SWI_PRIORITY;

    if (SwiP_construct(&core_swi, Core_Swi, &swiParams) == NULL)
    {
        return false;
    }

    ClockP_Params_init(&clockParams);
    clockParams.period = period;
    clockParams.startFlag = false;

    if (ClockP_construct(&core_clock, Core_Tick, period, &clockParams) == NULL)
    {
        SwiP_destruct(&core_swi);

        return false;
    }

    GPIO_getConfig(CONFIG_GPIO_ALERT_IN, &core_alertConfig);
    GPIO_setCallback(CONFIG_GPIO_ALERT_IN, Core_AlertEdge);
    GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
    GPIO_enableInt(CONFIG_GPIO_ALERT_IN);
    GPIO_setCallback(CONFIG_GPIO_PUSH_IN, Core_ButtonEdge);
    GPIO_clearInt(CONFIG_GPIO_PUSH_IN);
    GPIO_enableInt(CONFIG_GPIO_PUSH_IN);
    BmsAfe_SetWakeFn(Core_Wake);
    (void)BmsAfe_Open(CONFIG_I2C_BMS, thresholds); /* a failed open is retried via recovery */

    ClockP_start(ClockP_handle(&core_clock));
    core_running = true;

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
    return core_running;
}

uint32_t BmsCore_UptimeSeconds(void)
{
    /* Only the timer interrupt writes this pair. Retry if it crossed a wrap. */
    uint8_t wraps;
    uint32_t ticks;

    do
    {
        wraps = core_tickWraps;
        ticks = core_tick;
    }

    while (wraps != core_tickWraps);

    if (wraps >= 100u)
    {
        return UINT32_MAX;
    }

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
    SwiP_post(&core_swi); /* leave low power at once on a connection */
}

bool BmsCore_LowPower(void)
{
    return BmsAfe_LowPower();
}

uint32_t BmsCore_Waits(void)
{
    return core_waits;
}

uint32_t BmsCore_AlertEdges(void)
{
    return core_alertEdges;
}

uint16_t BmsCore_ButtonSeconds(void)
{
    return core_buttonSeconds;
}

uint32_t BmsCore_ButtonPresses(void)
{
    return core_buttonPresses;
}
