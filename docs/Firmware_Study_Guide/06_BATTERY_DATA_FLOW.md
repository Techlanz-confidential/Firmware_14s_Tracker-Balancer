# 6. From the register to the consumer

## The way of a cell voltage

```text
BQ76952 registers 0x14..0x33
      |  Afe_CycleOp(1): 32 bytes in one burst, so that all cells belong to the same moment
      v
afe_rx[36]                               raw bytes, static in bq76952_sm.c
      |  Afe_Absorb(): Afe_U16(), mV
      v
afe_work.channelMv[16]                   the reading being built
      |  BmsCore_OnCellsReady():
      |     BmsCore_ApplyCellOffsets()   offsets from the configuration
      |     BmsCore_CorrectSkew()        a hobby charger on the balance port shifts cells: undone, marked in skewMask
      |     Battery_Process()             state and SOC go into afe_work.model
      |  ... stack, alarm, temperatures, status follow ...
      |  Afe_ScriptDone(): *afe_published = afe_work
      v
core_snapshot                            the published reading, static in bms_core.c
      |  BmsCore_ApplyPostCycleTrims()   pack offset, thermistor offsets and mask
      |
      +--> BmsCore_CheckCharge()         protection, DIO23
      +--> BmsCore_UpdateBalanceSm()     balancing
      +--> BmsCore_FreezeFaults()        a copy for the fault log, only when a fault rises or clears
      +--> BmsCore_GetReading(out)       a copy for the BLE task
                |
                +--> telemetrySample      telemetry frames and advertising
                +--> local copies        display, OAD safety check
```

At the cell callback the AFE has not yet run the later CC3 operation in this script. The model uses the latest available current. A later BLE frame can contain a newer CC3 value than the one used for that SOC calculation. On startup an absent current maps to zero for the model. The current age is available in 0xB4 byte 11.

## The other measurements

| Value | Register | Conversion | Member of `BmsAfe_Reading` | Period awake / Sleep |
|---|---|---|---|---|
| cells | `0x14..0x33` | 1 mV | `channelMv[16]` | 100 ms / 2 s |
| stack | `0x34` | 10 mV or 1 mV unit -> mV | `stackMv`, `packMv` | 100 ms / 2 s |
| die temperature | `0x68` | 0.1 K - 2731 -> 0.1 degC | `dieTempDc` | 1 s / 2 s |
| thermistors | `0x6A..0x7A` | 0.1 K - 2731 -> 0.1 degC | `ntcDc[6]` | 1 s / 2 s |
| current CC3 | `0x0075` byte 20 | 10 mA, then the correction table | `cc3Current`, `cc3Counts` | 1 s / 2 s, current build only |
| highest, lowest cell | `0x0075` byte 4, 6 | 1 mV | `afeMaxCellMv`, `afeMinCellMv` | 1 s / 2 s |
| safety status | `0x02..0x07` | bits | `safety[6]` | 1 s / 2 s |

Temperature example: raw 2981 -> 2981 - 2731 = 250 -> 25.0 degC.

`packMv` is the stack voltage: the PACK pin is not used on this board.

## Channel, cell and connector numbers

The AFE has 16 inputs. Not all are cells:

| Board | `cellMap` | Cells |
|---|---|---|
| 12S | `0xC3FF` | cells 1..10 = VC1..VC10, cells 11, 12 = VC15, VC16 |
| 14S | `0xCFFF` | cells 1..12 = VC1..VC12, cells 13, 14 = VC15, VC16 |

Bit n of the map stands for channel n+1. `(cellMap & (1u << channel)) != 0u` asks "is this channel a cell?". The thermistor order NTC1..NTC6 follows the board connector, `BMS_BOARD_NTC_OFFSETS` in [bms_board.h](../../1_Init/bms_board.h).

## Why there are several copies

| Copy | Why it must exist |
|---|---|
| `afe_work` | half filled during a cycle: nobody may see it |
| `core_snapshot` | always complete; all protections look at the same moment |
| `core_faultEv[3].reading` | the reading *of the fault*. The log task comes up to 300 ms later, when newer readings exist |
| `telemetrySample` | one set of frames must show one moment although it takes 500 ms to send |

A fifth and a sixth copy (`afe_reading`, and one in the fault log service) existed before this refactoring. They held the same data as `core_snapshot` and `core_faultEv`, and are gone: 304 bytes less.

## Sharing without a lock: the sequence counter

The BLE task copies 144 bytes. The SWI may interrupt it half way and write a new reading; the copy would then be half old, half new. `core_seq` finds this out:

```text
writer (SWI)                         reader (BLE task)
core_seq++   -> odd                  before = core_seq; odd? try again
write core_snapshot                  copy core_snapshot
core_seq++   -> even                 core_seq still == before?  yes: good   no: copy again
```

The SWI never waits for the task. After 8 useless attempts the function returns `false` and the caller keeps its old reading.

## A thermistor that is not there

| Reading | Meaning |
|---|---|
| at or under -45.0 degC | open circuit |
| at or over 140.0 degC | short circuit |

Neither is a temperature. `BmsCore_StepNtc()` makes fault bit 9 of it, and no overtemperature.
