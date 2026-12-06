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

#define BMS_CORE_TICK_US (BMS_CORE_TICK_MS * 1000u) /* 10 000 us per BMS tick */

/* Lowest software-interrupt priority, the same as TI's I2C driver: the I2C
 * driver finishes its own bookkeeping before the engine starts a transfer. */
#define BMS_CORE_SWI_PRIORITY (0u)

#define BMS_CORE_READ_TRIES (8u) /* seqlock retries before a reader gives up for this pass */
#define BMS_CORE_MIN_WAIT   (3u) /* only wait out gaps of 30 ms or more */

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static ClockP_Struct core_clock;                         /* the 10 ms tick, or a one-shot to the next reading */
static bool core_running;                                /* BmsCore_Start succeeded                         */
static uint32_t core_clockPeriod;                        /* ClockP ticks per 10 ms */
static uint64_t core_startTicks;                         /* ClockP system ticks at start */
static bool core_waiting;                                /* one-shot to the next reading armed */
static bool core_lowPowerWanted;                         /* last request given to the engine */
static volatile uint32_t core_waits;                     /* one-shot waits armed (diagnostics) */
static GPIO_PinConfig core_alertConfig;                  /* ALERT's SysConfig setting, restored on waking */
static bool core_alertParked;                            /* ALERT pin off while in low power */
static SwiP_Struct core_swi;                             /* the BMS software interrupt                      */
static volatile bool core_connected;                     /* a central is connected (BLE task writes)        */
static volatile uint32_t core_tick;                      /* 10 ms ticks since start (low 32 bits)           */
static volatile uint8_t core_tickWraps;                  /* high bits of the tick count (saturates at 100)  */
static volatile uint32_t core_alertEdges;                /* ALERT falling edges while awake (diagnostics) */
static volatile uint16_t core_buttonSeconds;             /* SW1 held, whole seconds (0 when released)     */
static volatile uint32_t core_displayPressMs; /* first stable low edge of the latest display press */
static volatile uint32_t core_buttonPresses;             /* debounced presses since start */
static uint32_t core_wakeTick; /* bound fast acquisition if the AFE cannot supply valid cells */
static bool core_sleepPress, core_wakePending; /* wake gesture belongs to Sleep until release */
static uint32_t core_buttonChangeTick, core_pressedTick; /* tick of the last raw change / of the press */
static bool core_rawPressed, core_pressed;               /* raw pin level / debounced state           */

/* ALERT falling edge (AFE alarm: a new safety or permanent-fail flag), awake only. */
static void Core_AlertEdge(uint_least8_t index)
{
    (void)index; /* one ALERT pin: the index is not needed */

    if (core_alertEdges < UINT32_MAX) /* saturating count */
    {
        core_alertEdges++;
    }
}

/* SW1, sampled every 10 ms tick in the SWI: 30 ms debounce, press count, held seconds. */
static void Core_SampleButton(uint32_t tick)
{
    bool pressed = GPIO_read(CONFIG_GPIO_PUSH_IN) == 0u; /* active low, pull-up */

    if (pressed != core_rawPressed) /* the pin changed: restart the debounce */
    {
        if (pressed && !core_pressed && tick - core_buttonChangeTick >= 3u)
        {
            core_sleepPress = false; /* previous raw pulse bounced without a debounced press */
        }
        if (pressed && BmsChart_InSleep())
        {
            core_sleepPress = true;
        }
        core_rawPressed = pressed;
        core_buttonChangeTick = tick;
    }

    if (pressed != core_pressed && tick - core_buttonChangeTick >= 3u) /* stable for 3 ticks (30 ms) */
    {
        core_pressed = pressed;
        core_pressedTick = core_buttonChangeTick; /* the hold counts from the first edge */

        if (pressed && (core_sleepPress || BmsChart_InSleep()))
        {
            core_sleepPress = true;
            core_wakePending = BmsChart_InSleep();
            core_wakeTick = tick;
        }
        else if (pressed) /* debounced display gesture, tally wraps with the consumer */
        {
            core_displayPressMs = core_pressedTick * BMS_CORE_TICK_MS;
            core_buttonPresses++;
        }
    }

    if (!pressed && !core_pressed && tick - core_buttonChangeTick >= 3u)
    {
        core_sleepPress = false;
    }

    if (!core_pressed || core_sleepPress) /* wake holds cannot confirm configuration */
    {
        core_buttonSeconds = 0;
    }
    else if (core_buttonSeconds < UINT16_MAX) /* held: whole seconds, saturating at 16 bits */
    {
        uint32_t seconds = (tick - core_pressedTick) / 100u; /* 100 ticks per second */
        core_buttonSeconds = seconds > UINT16_MAX ? UINT16_MAX : (uint16_t)seconds;
    }
}

static volatile uint32_t core_peakSwiUs; /* longest SWI pass since start, us (telemetry 0xA7) */

/* Seqlock: odd while the interrupt writes; a reader retries if it changed. */
static volatile uint32_t core_seq;
static volatile bool core_haveReading; /* at least one reading completed                  */

/*============================================================================*/
/*                                 CONTEXTS                                   */
/*============================================================================*/

/* Given to the engine: its I2C callback and BLE task requests post the SWI. */
static void Core_Wake(void)
{
    SwiP_post(&core_swi);
}

/* SW1 falling edge: wake the SWI (it samples the button on the 10 ms tick). */
static void Core_ButtonEdge(uint_least8_t index)
{
    (void)index;          /* one button */
    SwiP_post(&core_swi); /* the SWI samples it and keeps the 10 ms tick while it is down */
}

/* 10 ms ticks from the 64-bit ClockP system time (exact across standby). */
static void Core_Advance(void)
{
    uint64_t elapsed = (ClockP_getSystemTicks64() - core_startTicks) / core_clockPeriod; /* whole 10 ms ticks */
    uintptr_t key = HwiP_disable(); /* the pair is written together (ClockP interrupt and SWI) */

    core_tick = (uint32_t)elapsed;                                                 /* low 32 bits  */
    core_tickWraps = (uint8_t)(((elapsed >> 32) > 100u) ? 100u : (elapsed >> 32)); /* high bits     */
    HwiP_restore(key);
}

/* ClockP callback (the ClockP interrupt): update the tick and wake the SWI.
 * The clock itself is only reprogrammed in the SWI, never in here. */
static void Core_Tick(uintptr_t arg)
{
    (void)arg; /* no argument */

    Core_Advance();
    SwiP_post(&core_swi);
}

/* The 10 ms periodic tick (awake, or while the engine is busy). */
static void Core_Periodic(void)
{
    ClockP_Handle clock = ClockP_handle(&core_clock);

    if ((core_waiting == false) && (ClockP_isActive(clock) == true)) /* already ticking: nothing to change */
    {
        return;
    }

    ClockP_stop(clock); /* TI: change period/timeout only while stopped */
    ClockP_setPeriod(clock, core_clockPeriod);
    ClockP_setTimeout(clock, core_clockPeriod);
    ClockP_start(clock);
    core_waiting = false;
}

/* Low power: one timeout @p ticks (10 ms each) ahead, the MCU in standby until then. */
static void Core_WaitTicks(uint32_t ticks)
{
    ClockP_Handle clock = ClockP_handle(&core_clock);

    ClockP_stop(clock);
    ClockP_setPeriod(clock, 0u);                        /* one-shot */
    ClockP_setTimeout(clock, ticks * core_clockPeriod); /* 500 ticks = 5 s = 5 000 000 ClockP ticks */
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
    if (park == core_alertParked) /* already as asked */
    {
        return;
    }

    if (park == true) /* entering low power */
    {
        GPIO_disableInt(CONFIG_GPIO_ALERT_IN);                 /* no callback            */
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, GPIO_CFG_NO_DIR); /* buffer off, no pull    */
    }
    else /* awake again */
    {
        GPIO_setConfig(CONFIG_GPIO_ALERT_IN, core_alertConfig); /* SysConfig: pull-up, falling edge */
        GPIO_clearInt(CONFIG_GPIO_ALERT_IN);                    /* drop a stale edge                 */
        GPIO_enableInt(CONFIG_GPIO_ALERT_IN);
    }

    core_alertParked = park;
}

/* After each engine step: keep the 10 ms tick, or sleep to the next reading. */
static void Core_PlanClock(void)
{
    uint32_t idle = BmsAfe_IdleTicks(core_tick);                           /* 0 = engine busy now   */
    bool buttonUp = (core_rawPressed == false) && (core_pressed == false); /* SW1 needs 10 ms sampling */

    Core_ParkAlert(BmsAfe_LowPower()); /* ALERT only while awake */

    if ((BmsAfe_LowPower() == true) && (idle >= BMS_CORE_MIN_WAIT) && (buttonUp == true))
    {
        Core_WaitTicks(idle); /* sleep to the next reading */
    }
    else
    {
        Core_Periodic(); /* awake, engine busy, or SW1 down */
    }
}

static bool chargeBlocked;
static uint32_t storageDelayTicks, sleepStarted;
static uint16_t storageTarget, balanceFloor;
static bool timingStorage, storageDue;

void BmsCore_SetStorage(uint32_t minutes, uint16_t target, uint16_t floor)
{
    uintptr_t key = HwiP_disable();
    storageDelayTicks = minutes * 6000u; /* 10 ms ticks; validated maximum is one year */
    storageTarget = target;
    balanceFloor = floor;
    timingStorage = storageDue = false;
    HwiP_restore(key);
}

static void Core_Storage(BmsAfe_Reading *sample, uint32_t tick)
{
    bool eligible = storageDelayTicks && sample->model.sampleValid &&
                    sample->model.batteryState == 11u && !core_connected && !core_wakePending;
    if (!eligible)
    {
        timingStorage = storageDue = false;
    }
    else if (!timingStorage)
    {
        sleepStarted = tick;
        timingStorage = true;
    }
    else if (tick - sleepStarted >= storageDelayTicks)
    {
        storageDue = true;
    }

    int16_t threshold = storageTarget > balanceFloor ? storageTarget : balanceFloor;
    uint16_t mask = 0u;
    uint16_t excluded = 0u;
    if (storageDue)
    {
        /* Falcon storage policy: pick the highest two non-neighbouring cells above target.
         * Exclude adjacent pack cells too when unused VC inputs separate their taps. */
        for (unsigned pass = 0; pass < 2u; ++pass)
        {
            int best = -1;
            int16_t highest = threshold;
            for (unsigned i = 0; i < BMS_AFE_CHANNELS; ++i)
            {
                if ((sample->cellMap & ~excluded & (1u << i)) && sample->channelMv[i] > highest)
                {
                    highest = sample->channelMv[i];
                    best = (int)i;
                }
            }
            if (best < 0) break;
            uint16_t bit = (uint16_t)(1u << best);
            mask |= bit;
            excluded |= bit;
            for (int i = best - 1; i >= 0; --i)
                if (sample->cellMap & (1u << i)) { excluded |= 1u << i; break; }
            for (unsigned i = best + 1; i < BMS_AFE_CHANNELS; ++i)
                if (sample->cellMap & (1u << i)) { excluded |= 1u << i; break; }
        }
    }
    if (mask) sample->model.batteryState = 12u;
    BmsAfe_RequestBalance(chargeBlocked ? 0u : mask);
}

/* Run at cell-burst completion, before the slower temperature and status reads. */
static void Core_CellsReady(BmsAfe_Reading *sample, uint32_t tick)
{
    uint32_t period = BmsAfe_LowPower() ? BMS_CORE_LP_PERIOD_TICKS : BMS_CORE_PERIOD_TICKS;
    BmsModels_Step(sample->channelMv, sample->cellMap, tick, period, core_connected,
                   core_wakePending ? 1u : core_buttonSeconds, &sample->model);
    Core_Storage(sample, tick);
    core_wakePending = core_wakePending && BmsChart_InSleep();
}

static bool chargeRequested = true;
static volatile bool chargeHigh = true; /* Matches the SysConfig startup level. */

static void Core_ApplyCharge(void)
{
    chargeHigh = chargeRequested && !chargeBlocked;
    GPIO_write(CONFIG_GPIO_MOS_SW, chargeHigh);
}

void BmsCore_RequestCharge(bool allow)
{
    uintptr_t key = HwiP_disable();
    chargeRequested = allow;
    Core_ApplyCharge();
    HwiP_restore(key);
}

bool BmsCore_ChargeHigh(void)
{
    return chargeHigh;
}

static void Core_CheckCharge(const BmsAfe_Reading *r)
{
    static bool overVoltage;
    static bool hot, cold;
    int16_t highest = 0;
    bool valid = r->cellMap != 0u && r->ntcMeasured;

    for (unsigned i = 0; i < BMS_AFE_CHANNELS; ++i)
    {
        if (r->cellMap & (1u << i))
        {
            if (r->channelMv[i] <= 0) valid = false;
            if (r->channelMv[i] > highest) highest = r->channelMv[i];
        }
    }
    if (highest >= 4250) overVoltage = true;
    else if (valid && highest <= 4210) overVoltage = false;
    /* TS1 is the only fitted charge thermistor. Open/short readings hold its state. */
    int16_t ts1Dc = r->ntcDc[0];
    if (r->ntcMeasured && ts1Dc > -450 && ts1Dc < 1400)
    {
        if (ts1Dc >= 600) hot = true;
        else if (ts1Dc <= 500) hot = false;
        if (ts1Dc <= 100) cold = true;
        else if (ts1Dc >= 200) cold = false;
    }

    /* Safety Status A bit 4 is the AFE charge-overcurrent fault. */
    chargeBlocked = (!valid && chargeBlocked) || overVoltage || hot || cold || (r->safety[1] & 0x10u);
    Core_ApplyCharge();
}

static void Core_Swi(uintptr_t arg0, uintptr_t arg1)
{
    uint32_t start = HWREG(SYSTIM_BASE + SYSTIM_O_TIME1U); /* SysTimer, 1 us: duration of this pass */
    uint32_t elapsed;                                      /* us spent in this pass                  */
    bool wanted;                                           /* low power wanted after this reading   */

    (void)arg0; /* SwiP arguments unused */
    (void)arg1;

    Core_Advance();               /* tick from the system time */
   
    Core_SampleButton(core_tick); /* SW1 every tick */
    bool fastWake = core_wakePending && core_tick - core_wakeTick < 100u;
   
    core_seq++;                   /* odd: readers retry while the reading may change */
    __atomic_signal_fence(__ATOMIC_SEQ_CST);

    if (BmsAfe_Step(core_tick, Core_CellsReady) == true)
    {
        Core_CheckCharge(BmsAfe_Latest());
        core_haveReading = true; /* GetReading may now copy */

        /* Chart in Sleep (wrapper reads its output) and no central: low power,
         * faults or not (user, 2026-12-03). Staying awake would drain a pack that
         * may already be undervoltage; the AFE's own protections work in SLEEP,
         * and the 5 s readings still log faults and flag them in advertising. */
        wanted = BmsChart_InSleep() && !core_connected && !fastWake;

        if (wanted != core_lowPowerWanted) /* changed: tell the engine (taken at its next cycle) */
        {
            core_lowPowerWanted = wanted;
            BmsAfe_SetLowPower(wanted);
        }
    }

    /* A connection or wake gesture requests an immediate measurement. */
    if ((core_connected || fastWake) && core_lowPowerWanted)
    {
        core_lowPowerWanted = false;
        BmsAfe_SetLowPower(false);
    }

    Core_PlanClock(); /* 10 ms tick or a one-shot to the next reading */

    __atomic_signal_fence(__ATOMIC_SEQ_CST);
   
    core_seq++; /* even: the reading is stable again */
    elapsed = HWREG(SYSTIM_BASE + SYSTIM_O_TIME1U) - start;

    if (elapsed > core_peakSwiUs) /* keep the worst case (budget: 1 ms, docs/TIMING.md) */
    {
        core_peakSwiUs = elapsed;
    }
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

bool BmsCore_Start(const BmsThresholds *thresholds)
{
    SwiP_Params swiParams;     /* BMS software interrupt parameters   */
    ClockP_Params clockParams; /* tick clock parameters               */
    uint32_t tickUs;           /* us per ClockP tick (1 on CC23xx)    */
    uint32_t period;           /* ClockP ticks per 10 ms              */

    if (core_running == true) /* started already (BLE task retries) */
    {
        return true;
    }

    /* ClockP ticks of TickPeriod us; 10 ms must be a whole number of them. */
    tickUs = ClockP_getSystemTickPeriod();

    if ((tickUs == 0u) || ((BMS_CORE_TICK_US % tickUs) != 0u)) /* 10 ms not representable */
    {
        return false;
    }

    period = BMS_CORE_TICK_US / tickUs;
    core_clockPeriod = period;
    core_startTicks = ClockP_getSystemTicks64(); /* tick 0 = now */

    SwiP_Params_init(&swiParams);
    swiParams.priority = BMS_CORE_SWI_PRIORITY;

    if (SwiP_construct(&core_swi, Core_Swi, &swiParams) == NULL) /* static object: fails only on bad params */
    {
        return false;
    }

    ClockP_Params_init(&clockParams);
    clockParams.period = period;   /* periodic 10 ms */
    clockParams.startFlag = false; /* started below, once everything is set up */

    if (ClockP_construct(&core_clock, Core_Tick, period, &clockParams) == NULL)
    {
        SwiP_destruct(&core_swi);

        return false;
    }

    GPIO_getConfig(CONFIG_GPIO_ALERT_IN, &core_alertConfig); /* kept to restore after low power */
    GPIO_setCallback(CONFIG_GPIO_ALERT_IN, Core_AlertEdge);  /* ALERT: count falling edges       */
  
    GPIO_clearInt(CONFIG_GPIO_ALERT_IN);
    GPIO_enableInt(CONFIG_GPIO_ALERT_IN);
  
    GPIO_setCallback(CONFIG_GPIO_PUSH_IN, Core_ButtonEdge); /* SW1: wake the SWI */
    GPIO_clearInt(CONFIG_GPIO_PUSH_IN);
  
    GPIO_enableInt(CONFIG_GPIO_PUSH_IN);
    BmsAfe_SetWakeFn(Core_Wake);                   /* I2C completions post this SWI */
    (void)BmsAfe_Open(CONFIG_I2C_BMS, thresholds); /* a failed open is retried via recovery */

    ClockP_start(ClockP_handle(&core_clock)); /* first tick in 10 ms */
    core_running = true;

    return true;
}

bool BmsCore_GetReading(BmsAfe_Reading *out)
{
    uint32_t before; /* sequence before the copy */
    uint8_t tries;   /* bounded retries          */

    if ((out == NULL) || (core_haveReading == false)) /* nothing to copy yet */
    {
        return false;
    }

    for (tries = 0u; tries < BMS_CORE_READ_TRIES; tries++)
    {
        before = core_seq;

        if ((before & 1u) == 0u) /* even: the SWI is not writing right now */
        {
            __atomic_signal_fence(__ATOMIC_SEQ_CST);
            *out = *BmsAfe_Latest(); /* whole reading */
            __atomic_signal_fence(__ATOMIC_SEQ_CST);

            if (core_seq == before) /* unchanged during the copy: consistent */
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
    } while (wraps != core_tickWraps); /* the pair changed under us: read again */

    if (wraps >= 100u) /* saturated (over 13 years) */
    {
        return UINT32_MAX;
    }

    return (uint32_t)((((uint64_t)wraps << 32) | ticks) / (1000u / BMS_CORE_TICK_MS)); /* 100 ticks per s */
}

/* Milliseconds since start, wraps after 49.7 days (callers use differences). */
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
    if (BmsAfe_NeedsRecovery() == true) /* engine waits for the I2C driver to be reopened */
    {
        BmsAfe_Recover();
        SwiP_post(&core_swi); /* let the engine continue at once */
    }
}

void BmsCore_SetConnected(bool connected)
{
    core_connected = connected; /* one byte, read by the SWI */
    SwiP_post(&core_swi);       /* leave low power at once on a connection */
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

uint32_t BmsCore_ButtonPresses(uint32_t *lastPressMs)
{
    uintptr_t key = HwiP_disable();
    uint32_t presses = core_buttonPresses;
    if (lastPressMs != NULL)
    {
        *lastPressMs = core_displayPressMs;
    }
    HwiP_restore(key);
    return presses;
}
