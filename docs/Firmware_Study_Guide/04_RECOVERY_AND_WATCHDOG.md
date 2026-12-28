# 4. Recovery and watchdog

Files: [system_recovery.c](../../7_Recovery/system_recovery.c) decides, [watchdog.c](../../7_Recovery/watchdog.c) touches the hardware.

## When does the board reset itself?

| Cause | Path | Fault data saved first? |
|---|---|---|
| BLE task blocked for 20 s | hardware watchdog | no: nothing runs any more. Records already written stay |
| fatal error in the BLE stack, stack overflow | `AssertHandler()` -> `SystemRecovery_ResetNow(false)` | no |
| radio stays broken while advertising | `BmsAdv_Healthy()` -> `SystemRecovery_RequestReset(false)` | yes |
| link dead for 70 s and three disconnects refused | `SystemRecovery_LinkWedged()` -> request | yes |
| start-up of BLE or the scheduler failed | request with `startupRetry = true`, once | yes |
| new firmware after OAD | TI's OAD service | |

A reset does not switch the AFE off. It goes on measuring, balancing stops by itself after 20 s, and the pin DIO23 returns to its start level until the core runs again.

## A requested reset is polite

```mermaid
flowchart TD
    P["SystemRecovery_Process(), every 300 ms"] --> F[Feed the watchdog]
    F --> Q{Reset requested?}
    Q -- no --> E[Return]
    Q -- yes --> B{AFE in CONFIG, VERIFY or BACKOFF<br/>and less than 30 s waited?}
    B -- yes --> E
    B -- no --> S["beforeReset(): write the pending fault records"]
    S --> R[SystemRecovery_ResetNow]
```

A reset in the middle of `CONFIG_UPDATE` would leave the AFE without active protection until the next start has found and closed it. So the reset waits, but never longer than 30 s.

`beforeReset` is a function pointer: `void (*beforeReset)(void)` reads "`beforeReset` points to a function that takes nothing and returns nothing". `app_main.c` passes `BmsTelemetry_SaveBeforeReset` without brackets: with brackets it would be called at once. The recovery module therefore needs to know nothing about Bluetooth.

## The watchdog

The watchdog is a counter in the CKMD block. It counts down with the 32768 Hz low frequency clock, also in standby. At 0 the chip resets.

```text
reload value = 20 s x 32768 per second = 655360
```

`reload()` line by line:

| Step | Why |
|---|---|
| `HwiP_disable()` | an interrupt between unlock and lock could leave the register open. Returns the old state |
| `CKMDUnlockWatchdog()` | the registers are locked against programs that run wild |
| `CKMDSetWatchdogDebugConfig(true)` | only at the start: stop counting while a debugger halts the CPU |
| `CKMDSetWatchdogCounter(655360)` | writing the counter starts it, or starts it again |
| `CKMDLockWatchdog()` | close it again |
| `HwiP_restore(key)` | back to the state before, which may have been "already disabled" |

Once started it cannot be stopped. That is the purpose. Reviewed against the installed SDK 9.23 (`driverlib/ckmd.h`): it uses the same DriverLib functions as TI's own `WatchdogLPF3` driver.

## What survives a reset

24 bytes at the fixed address `0x20007000`, section `.TI.noinit`:

| Offset | Member | Purpose |
|---|---|---|
| 0 | `retryMarker` | `0x52545259` = one start-up retry was used |
| 4 | `reserved[2]` | unused; keeps the clock where older firmware has it |
| 12 | `clock.magic` | `0xB5E7C0DE` = the clock below is complete |
| 16 | `clock.epoch` | Unix seconds |
| 20 | `clock.check` | check value of `epoch` |

Why the address and the 8 reserved bytes stay: after an update the *new* firmware reads what the *old* one wrote, and the bootloader runs in between. It uses SRAM up to `0x20002721` and from `0x20008000`, so `0x20007000` is safe. [check_nvm_layout.py](../../tools/check_nvm_layout.py) checks it in every build.

### The check value, worked out

```c
check = (epoch ^ 0xC3C33C3C) * 2654435761
```

| Step | epoch 1700000000 | one second later |
|---|---|---|
| hexadecimal | `0x6553F100` | `0x6553F101` |
| XOR `0xC3C33C3C` | `0xA690CD3C` | `0xA690CD3D` |
| times `0x9E3779B1`, lowest 32 bits | `0xBB03427C` | `0x593ABC2D` |

XOR flips the bits that are 1 in the constant, so an `epoch` of 0 or of all ones does not give a simple check. The multiplication spreads each bit over the whole word: one second more changes nearly every digit. The result is longer than 32 bits; C keeps the lowest 32 (`uint32_t` overflow is defined, unlike signed overflow). This is a simple check against random SRAM after a power loss. It is no protection against somebody who wants to fake it.

`fillClock()` first clears `magic`, then writes the values, then sets `magic`. If a reset comes in between, `magic` is 0 and the clock counts as missing. `__atomic_signal_fence` stops the compiler from changing this order.

### Restoring

| Reset | Clock afterwards |
|---|---|
| power loss | none: the app must set it |
| requested reset | the saved second |
| watchdog | the saved second + 20 s, because the last 20 s before the reset were not counted |

The firmware does not store or report why it was reset. The former bytes in the frames `0xA8` and `0xAD` are 0. The hardware's reset cause is read once in `SystemRecovery_Init()`, only to decide the two questions above.
