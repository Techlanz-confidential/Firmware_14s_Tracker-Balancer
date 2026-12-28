# 3. Scheduler and timing

## Everything that can start code

| Source | Handler | Context | Then |
|---|---|---|---|
| 10 ms timer | `BmsCore_ClockIsr` | interrupt | posts the core SWI |
| I2C transfer finished | `Afe_I2cCallback` | I2C driver interrupt | stores the result, posts the core SWI |
| SW1 pressed | `BmsCore_ButtonEdgeIsr` | GPIO interrupt | posts the core SWI |
| ALERT edge | `BmsCore_AlertEdgeIsr` | GPIO interrupt | posts the core SWI |
| core SWI | `BmsCore_SwiHandler` | software interrupt, highest priority | protection, models, balancing |
| scheduler timer | `BmsSched_TimerIsr` | interrupt | posts one call to the BLE task |
| that call | `BmsSched_DispatchInTask` | BLE task | runs the due tasks |
| phone writes or connects | `BmsTlm_WriteAttr`, `Peripheral_GAPConnEventHandler` | BLE task or stack callback | queues the command |

A **hardware interrupt** stops whatever runs, does a few instructions and returns. A **software interrupt** (SWI) is started by such an interrupt, runs right after it, and still interrupts every task. So the long part of the work does not block other hardware interrupts, but is still ahead of all tasks.

## The task table

`App_RunScheduledTasks()` in [app_main.c](../../1_Init/app_main.c). The function directly calls each due service. The timer stores periods, enable flags and previous run times. Power synchronization runs before the BLE check so a changed period applies immediately.

| Task | Period before | Period now | Trigger | Deadline | Execution time | Depends on | Reason |
|---|---|---|---|---|---|---|---|
| `BmsCore_SwiHandler` | 10 ms | 10 ms | ClockP, I2C, SW1, ALERT | next tick | not measured | I2C, AFE | I2C time-outs and SW1 debounce count in ticks |
| measurement cycle | 100 ms | 100 ms | core tick | 100 ms | 4.7 ms on the bus, calculated below | AFE | sample time of the models |
| `App_TaskWatchdogAndRecovery` | 333 ms | **300 ms** | scheduler | 20 s | not measured | BLE task alive | see below |
| `App_TaskAfeRecovery` | 100 ms | 100 ms | scheduler | 1 s | not measured | | I2C driver reopen, buzzer edges |
| `App_TaskUsageAndClock` | 1000 ms | 1000 ms | scheduler | 2 min | plus a flash write | NV | counts seconds |
| `BmsTelemetry_ServiceFaultLog` | 333 ms | **300 ms** | scheduler | 3 events, at least 300 ms | plus a flash write | NV, clock | empties the event ring sooner |
| `BmsTelemetry_ServiceConfig` | 100 ms | 100 ms | scheduler | 12 s window | plus a flash write | NV | |
| `App_TaskSocDisplay` | 200 ms | 200 ms | scheduler | 1 s | not measured | REG2 | |
| `BmsTelemetry_SyncPowerMode` | 200 ms | 200 ms | scheduler | 1 s | not measured | | |
| `BmsTelemetry_ServiceBle` | 100 ms | 100 ms | scheduler | 10 s (link guard) | not measured | BLE stack | one frame per pass, 2 s in low power |

Bus time of a fast cycle at 100 kHz, 9 clocks per byte: cells 32 + 3 address bytes = 3.15 ms, Battery Status 0.45 ms, stack 0.63 ms, Alarm Status 0.45 ms, together 4.7 ms of every 100 ms.

### Why 333 ms was wrong and 300 ms is right

333 ms was one third of a second, left over from an older design. The other tasks run on multiples of 100 ms, so the MCU had to wake up again just for these two. Counted with the real scheduler code over 10 simulated minutes:

| Watchdog, fault log | Wake-ups per second | Task runs per second |
|---|---|---|
| 333 ms, 333 ms | 12.97 | 47.00 |
| **300 ms, 300 ms** | **10.00** | 47.67 |
| 500 ms, 500 ms | 10.00 | 45.00 |

300 ms gives 23 % fewer wake-ups of the BLE task while awake, and nothing runs later than before. The saving in current has not been measured. In Sleep nothing changes: one wake-up every 2 s for everything.

All other periods stay. A 1 ms or 5 ms base would add wake-ups without a task that needs them. The 100 ms sample time belongs to the models: their filters and counters are tuned in steps of 0.1 s.

## Compared with other scheduling methods

| Method | Idea | Here |
|---|---|---|
| Cyclic executive | one loop, fixed order | the core SWI: fixed order in every run |
| Cooperative | a task gives control back itself | the table in the BLE task |
| Event driven | run when something happened | I2C completion, SW1, ALERT |
| Rate monotonic | shorter period, higher priority | two levels: 10 ms SWI above the 100 ms task |
| AUTOSAR runnables | periodic functions mapped to tasks, data copied in and out | `App_RunScheduledTasks()`, and `core_snapshot` as the copied data |
| Deadline monitoring | check that a function ends in time | not done, see below |
| Watchdog supervision | feed only if all parts are alive | partly, see below |

This firmware makes no claim to ISO 26262 or any other safety standard. That would need a hazard analysis, requirements, a safety case and measurements that do not exist here.

### Recommendations that need a board first

1. **Measure the execution time** of `BmsCore_SwiHandler`, of the longest BLE pass and of a flash page erase, with a spare pin and a logic analyzer.
2. **Supervise the core as well.** The watchdog is fed in the BLE task. If only the core SWI stopped, the watchdog would still be fed. Proposal: feed only while `core_tick` moves, except when `BmsCore_Start()` has failed. This changes when the board resets, so it should be tried on hardware before it is released, and it is not implemented. The AFE goes on protecting cell voltage and its own temperature by itself, but it cannot switch DIO23.

## Time and its overflow

- `core_tick`: 32 bits of 10 ms, wraps after 497 days.
- `BmsCore_UptimeMs()` and `SystemRecovery_GetTimeMs()`: 32 bits of 1 ms, wrap after 49.7 days.
- RTC: 48 bits of 8 us, wraps after 71 years.

Always subtract, never compare two times directly:

```c
if ((nowMs - startMs) >= 100u)   /* right, also over the wrap */
if (nowMs >= startMs + 100u)     /* wrong near the wrap       */
```

With `startMs = 0xFFFFFFF0` and `nowMs = 0x00000054` the first form gives `0x64` = 100. Unsigned subtraction drops the borrow, which is exactly what is needed. `scheduler.test` runs the real code over both wraps.

## Low power

```mermaid
stateDiagram-v2
    [*] --> Awake
    Awake --> LowPower: chart in Sleep, no phone, no fault that keeps it awake, no bleeding
    LowPower --> Awake: SW1, a phone connects, a load, a charger, a fault
    note right of Awake: core tick 10 ms, AFE every 100 ms, advertising 100 ms
    note right of LowPower: one timer until the next reading (2 s), advertising every 5 s
```

`BmsCore_PlanClock()` replaces the 10 ms tick by one single wait. TI's power driver then puts the MCU into standby by itself.
