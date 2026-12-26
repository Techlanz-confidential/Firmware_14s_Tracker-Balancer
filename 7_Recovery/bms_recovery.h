/**
 * @file  bms_recovery.h
 * @brief When, and only when, the firmware resets the MCU; and why it did.
 *
 * Sources (TI SDK 9.23 BLE5-Stack user's guide, "Debugging": HAL asserts and
 * HCI hardware errors mark "unrecoverable or unexpected" stack states, and for
 * production the example's spin locks should be replaced; driverlib pmctl.h /
 * hw_ckmd.h and WatchdogLPF3.h for the reset reasons and the watchdog):
 *
 *   Reset (legitimate) when                       | Source code
 *   ----------------------------------------------+---------------------------
 *   the BLE stack raises a HAL assert (ICall      | BMS_RECOVERY_STACK_ASSERT
 *   abort or timeout, out of memory in the link   |   code = cause, sub = subcause
 *   managers, RF driver error, RNG init failure,  |   (stack overflow: sub = the
 *   FreeRTOS stack overflow ...), or the          |   task's first letter; HCI
 *   controller reports an HCI hardware error      |   hardware error: code 0x08,
 *                                                 |   sub = hardware code)
 *   a link the stack will not end: notifications  | BMS_RECOVERY_LINK_WEDGED
 *   refused for BMS_RECOVERY_WEDGED_MS while the  |   code = disconnect requests,
 *   terminate and two local disconnects were      |   sub = last request status
 *   already requested and the link still exists   |
 *   BLE start-up failed (no service or no         | BMS_RECOVERY_STARTUP
 *   advertising: the board would stay silent),    |   code = step, sub = status
 *   once; never again if that retry fails too     |
 *   the BLE task stops running (no 333 ms / 2 s   | hardware watchdog: PMCTL
 *   service pass for BMS_RECOVERY_WDT_MS)         |   reports WATCHDOG, no record
 *
 * Never a reset for: a refused notification, a dropped link, an AFE or I2C
 * error (the AFE engine recovers those itself), a failed NV write, a failed
 * command. The BQ76952 keeps protecting through an MCU reset; on the next boot
 * the engine probes it and re-applies the thresholds (a short CONFIG_UPDATE),
 * which is why the deliberate resets above wait, up to BMS_RECOVERY_DEFER_MS,
 * until the engine is not inside CONFIG_UPDATE.
 *
 * The record lives in RAM the boot code does not clear (.TI.noinit) and is
 * accepted on the next boot only if PMCTL says that boot came from a system
 * reset and the magic and check words match (RAM after power-on is noise).
 */
#ifndef BMS_RECOVERY_H
#define BMS_RECOVERY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* Wire codes (0xAD INFO [15]): never renumber, only add. */
#define BMS_RECOVERY_NONE         (0u)
#define BMS_RECOVERY_STACK_ASSERT (1u)
#define BMS_RECOVERY_LINK_WEDGED  (2u)
#define BMS_RECOVERY_STARTUP      (3u)

#define BMS_RECOVERY_WEDGED_MS    (70000u) /* refusals before a wedged link resets the MCU */
#define BMS_RECOVERY_WEDGED_TRIES (3u)     /* terminate + two local disconnects first    */
#define BMS_RECOVERY_DEFER_MS     (30000u) /* longest wait for the AFE to leave CONFIG   */
#define BMS_RECOVERY_WDT_MS       (20000u) /* BLE task silent this long: watchdog reset  */
#define BMS_RECOVERY_MAGIC        (0xB5E7C0DEu)

/* Debug builds: 1 keeps TI's spin lock on a stack assert so a debugger can
 * catch it (TI recommends asserts that spin only during development). */
#ifndef BMS_RECOVERY_SPIN_ON_ASSERT
#define BMS_RECOVERY_SPIN_ON_ASSERT (0)
#endif

typedef struct
{
    uint32_t magic;    /* BMS_RECOVERY_MAGIC                           */
    uint8_t source;    /* BMS_RECOVERY_*                               */
    uint8_t code;      /* detail, see the table above                  */
    uint8_t sub;       /* detail, see the table above                  */
    uint8_t uptimeMin; /* minutes since boot when it fired, 255 = more */
    uint32_t check;    /* BmsRecovery_Check of the fields above        */
} BmsRecovery_Record;

/*----------------------------------------------------------------------------*/
/* Pure policy (host-tested in tools/hosttest/recovery.test).                  */
/*----------------------------------------------------------------------------*/

static inline uint32_t BmsRecovery_Check(const BmsRecovery_Record *r)
{
    uint32_t packed = ((uint32_t)r->source << 24) | ((uint32_t)r->code << 16) | ((uint32_t)r->sub << 8) | r->uptimeMin;

    return (packed ^ 0x5A5AA5A5u) * 2654435761u; /* any single-field change alters it */
}

static inline void BmsRecovery_Fill(BmsRecovery_Record *r, uint8_t source, uint8_t code, uint8_t sub, uint32_t uptimeS)
{
    r->magic = BMS_RECOVERY_MAGIC;
    r->source = source;
    r->code = code;
    r->sub = sub;
    r->uptimeMin = (uptimeS / 60u > 254u) ? 255u : (uint8_t)(uptimeS / 60u);
    r->check = BmsRecovery_Check(r);
}

/** @brief The board clock across a reset that keeps the RAM. */
typedef struct
{
    uint32_t magic; /* BMS_RECOVERY_MAGIC                        */
    uint32_t epoch; /* Unix seconds, renewed every second        */
    uint32_t check; /* BmsRecovery_ClockCheck(epoch)             */
} BmsRecovery_Clock;

static inline uint32_t BmsRecovery_ClockCheck(uint32_t epoch)
{
    return (epoch ^ 0xC3C33C3Cu) * 2654435761u;
}

/* epoch 0: the clock is not set. */
static inline void BmsRecovery_FillClock(BmsRecovery_Clock *c, uint32_t epoch)
{
    c->magic = 0u; /* a reset half way leaves nothing to believe */
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    c->epoch = epoch;
    c->check = BmsRecovery_ClockCheck(epoch);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    c->magic = (epoch != 0u) ? BMS_RECOVERY_MAGIC : 0u;
}

/* The clock to go on with (0: wait for the app). Only after a system reset (watchdog, assert, OTA):
 * those take seconds. After a power-on, pin or debugger reset nobody knows how long it was off. */
static inline uint32_t BmsRecovery_ClockAfter(const BmsRecovery_Clock *c, bool shortReset, bool watchdog)
{
    if ((shortReset == false) || (c->magic != BMS_RECOVERY_MAGIC) || (c->epoch == 0u) || (c->check != BmsRecovery_ClockCheck(c->epoch)))
    {
        return 0u;
    }
    /* A watchdog reset comes this long after the BLE task last ran. */
    return c->epoch + ((watchdog == true) ? (BMS_RECOVERY_WDT_MS / 1000u) : 0u);
}

/* A record is believed only after a firmware-requested system reset. */
static inline bool BmsRecovery_Valid(const BmsRecovery_Record *r, bool systemReset)
{
    return (systemReset == true) && (r->magic == BMS_RECOVERY_MAGIC) && (r->check == BmsRecovery_Check(r)) &&
           (r->source != BMS_RECOVERY_NONE);
}

/* Start-up failure: reset once. A boot that is itself that retry stays up. */
static inline bool BmsRecovery_StartupMayReset(const BmsRecovery_Record *last)
{
    return last->source != BMS_RECOVERY_STARTUP;
}

/* Wedged link: still connected, nothing accepted for BMS_RECOVERY_WEDGED_MS,
 * and the guard already tried the terminate and two local disconnects. */
static inline bool BmsRecovery_LinkWedged(bool connected, uint32_t refusedMs, uint8_t disconnectTries)
{
    return (connected == true) && (refusedMs >= BMS_RECOVERY_WEDGED_MS) &&
           (disconnectTries >= BMS_RECOVERY_WEDGED_TRIES);
}

/* Deferred reset: go when the AFE is not inside CONFIG_UPDATE, or after the
 * longest wait (an AFE that never leaves it is not a reason to keep BLE dead). */
static inline bool BmsRecovery_DeferDone(bool afeConfiguring, uint32_t waitedMs)
{
    return (afeConfiguring == false) || (waitedMs >= BMS_RECOVERY_DEFER_MS);
}

/*----------------------------------------------------------------------------*/
/* Target API (bms_recovery.c).                                               */
/*----------------------------------------------------------------------------*/

/** Once, first thing in main(): take the previous run's record and clear it. */
void BmsRecovery_Boot(void);

/** The previous run's reason (source NONE when none or not trusted). */
const BmsRecovery_Record *BmsRecovery_Last(void);

/** Record why and reset now. Any context (asserts, ISRs); does not return. */
void BmsRecovery_ResetNow(uint8_t source, uint8_t code, uint8_t sub);

/** BLE task: ask for a reset; it happens in BmsRecovery_Service once the AFE
 *  engine is out of CONFIG_UPDATE (or after BMS_RECOVERY_DEFER_MS). */
void BmsRecovery_Request(uint8_t source, uint8_t code, uint8_t sub);

/** BLE task, every service pass: feeds the watchdog, runs a pending request.
 *  beforeReset (may be NULL) is called right before that reset. */
void BmsRecovery_Service(void (*beforeReset)(void));

/** BLE task, every second: keep the board clock for a reset (0: not set). */
void BmsRecovery_KeepClock(uint64_t epoch);

/** Unix time from before the last reset, or 0: wait for the app. */
uint32_t BmsRecovery_KeptClock(void);

/** BLE task, after the service is up: start the watchdog (cannot be stopped). */
bool BmsRecovery_StartWatchdog(void);

/** Milliseconds from the RTC (wraps after 49 days; use differences). Not tied
 *  to the BMS tick, so recovery timing keeps going if the BMS SWI stalls. */
uint32_t BmsRecovery_NowMs(void);

#ifdef __cplusplus
}
#endif

#endif /* BMS_RECOVERY_H */
