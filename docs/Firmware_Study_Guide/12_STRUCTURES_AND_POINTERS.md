# 12. Structures and pointers

The exact offsets of every structure are in [12B](12B_STRUCTURE_LAYOUTS.md).

## Pointers with our own code

```c
static BmsAfe_Reading core_snapshot;               /* 144 bytes, lives for ever in .bss */

bool BmsCore_GetReading(BmsAfe_Reading *out);      /* takes the address of a reading    */

BmsAfe_Reading reading;                            /* 144 bytes on the caller's stack   */
if (BmsCore_GetReading(&reading)) { ... }
```

| Expression | Means |
|---|---|
| `&reading` | the address of `reading`, for example `0x20001A40`. 4 bytes |
| `BmsAfe_Reading *out` | `out` is a variable that holds such an address |
| `*out` | the structure at that address, all 144 bytes: `*out = core_snapshot;` copies them |
| `out->cellMap` | one member of it; the same as `(*out).cellMap` |
| `&reading->channelMv[3]` | the address of cell 4 inside the structure |
| `sizeof(*out)` | 144, the size of what it points to. `sizeof(out)` is 4 |
| `const BmsAfe_Reading *reading` | the function may read, not write. It says "I only look" |

Why a pointer and not the structure itself? C copies arguments. 144 bytes on the stack for every call, or 4.

### Pointer arithmetic

```c
const uint8_t *record = (const uint8_t *)BmsConfig_View(staged);
bmsTlm_dataValue[4 + i] = record[first + i];
```

The record is read as plain bytes. `record + 1` is one byte further, because `uint8_t` has one byte. For a `uint32_t *` it would be four. The first of the 16-byte parts begins at `first = 16 * part`.

### Function pointers

```c
void SystemRecovery_Process(void (*beforeReset)(void));     /* a parameter that is a function */
SystemRecovery_Process(BmsTelemetry_SaveBeforeReset);       /* no brackets: the address       */
if (beforeReset != NULL) { beforeReset(); }                 /* brackets: the call             */
```

Used where one module must call another without knowing it:

| Pointer | Set by | Called by | Context | NULL allowed |
|---|---|---|---|---|
| `cellsReady` argument of `BmsAfe_Step` | `bms_core.c` | AFE engine, after the cells | core SWI | yes |
| `afe_wakeFn` | `BmsAfe_SetWakeFn(BmsCore_WakeSwi)` | AFE engine | interrupt, BLE task | yes, checked |
| `app_tasks[].run`, `sched_tasks[].task` | `app_main.c` | scheduler | BLE task | no, refused |
| `beforeReset` | `app_main.c` | recovery | BLE task | yes |
| I2C `transferCallbackFxn` | `Afe_OpenDriver` | TI driver | interrupt | no |
| GATT read and write | `bmsTlm_attrTbl` registration | BLE stack | BLE task | |

## The important pointers

| Pointer | Points to | Owner | Read only | Valid | Shared | Protected by |
|---|---|---|---|---|---|---|
| `afe_published` | `core_snapshot` | `bms_core.c` | no | always | SWI writes, task reads | `core_seq` |
| return of `BmsCore_PeekFaultEvent` | a slot of `core_faultEv[]` | `bms_core.c` | yes | until `BmsCore_ReleaseFaultEvent` | SWI fills other slots | position and count |
| return of `BmsConfig_Live` | `cfg_live` | `bms_config.c` | yes | always; content changes only in `BmsConfig_Step` | BLE task only | not needed |
| return of `BmsFaultLog_Read` | `flt_read`, a copy | `bms_fault_log.c` | yes | until `BmsFaultLog_Release` | BLE task only | the log does not write meanwhile |
| return of `BmsFlash_LogPtr` | flash itself | | yes | always | | reading flash needs no copy |
| `bmsTlm_dataCfg` | `bmsTlm_cfgEntry` | `bms_telemetry.c` | the pointer is, the entry is not | always | BLE stack writes it | same task |

### Why peek and release

The fault event has 160 bytes. Until now it was copied out of the ring into a second static variable. Now the task looks at it in place:

```text
core_faultEv:  [0] old   [1] newer  [2] -          head = 0, count = 2
                ^ the task reads this one
the SWI adds a fault:       it writes [2], count = 3         [0] is not touched
the ring is full:           the edges join the newest, [2]   [0] is not touched
the task has finished:      head = 1, count = 2              now [0] is free
```

This works because the ring has at least two slots. A `_Static_assert` next to the function says so and stops the build otherwise.

## Structures: alignment and padding

The CPU reads a 4-byte value only at an address that can be divided by 4. The compiler leaves holes for it:

```c
typedef struct              /* BmsCore_PackDebounce_t */
{
    bool     active;        /* offset 0 */
    uint8_t  pending;       /* offset 1 */
                            /* offset 2, 3: padding */
    uint32_t sinceTick;     /* offset 4 */
} ...;                      /* 8 bytes, 6 used */
```

Order matters: `bool, uint32_t, bool` needs 12 bytes, `uint32_t, bool, bool` needs 8.

Records in flash and on the air must not have holes, since every compiler could fill them differently. That is checked:

```c
_Static_assert(offsetof(BmsFaultLog_Record, crc) == 46u, "record layout");
_Static_assert(sizeof(BmsFaultLog_Record) == 48u, "record is 48 bytes (3 x 16 on BLE)");
```

`_Static_assert` costs nothing: it is checked while compiling and stops the build.

## The main structures

| Structure | Bytes | Producer | Consumer | Updated | Where |
|---|---|---|---|---|---|
| `BmsAfe_Reading` | 144 | AFE engine, core | everybody | 100 ms / 2 s | 3 static copies, more on the stack |
| `BmsModel_Result` | inside it | `bms_models.c` | everybody | with each reading | |
| `BmsCore_FaultEvent` | 160 | core | fault log | when a fault rises or clears | ring of 3 |
| `BmsThresholds` | 58 | `bms_thresholds.c` | core, AFE | when changed | live, pending, staged, start-up |
| `BmsConfig` | 172 | `bms_config.c` | nearly all | when changed | live and staged |
| `BmsFaultLog_Record` | 48 | `bms_fault_log.c` | flash, `0xAC` | per fault | 14 waiting |
| `BmsTlm_CmdItem` | 24 | GATT callback | BLE task | per command | queue of 16 |
| `BmsSched_Task` | 12 | `app_main.c` | scheduler | | 8 |

## Critical sections

```c
uintptr_t key = HwiP_disable();     /* no interrupt from here ...    */
core_otTripDc  = limits->otTripDc;
core_otClearDc = limits->otClearDc;
HwiP_restore(key);                  /* ... to here: both or neither  */
```

Without it the SWI could run between the two lines and work with a new trip and an old clear limit. `HwiP_restore(key)` and not "enable": if interrupts were already off before, they stay off. Keep such sections to a few lines: during that time no I2C byte and no radio event is served.
