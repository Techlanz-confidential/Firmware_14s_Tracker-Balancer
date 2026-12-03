# Firmware timing and memory

A TI ClockP periodic timer increments the 10 ms tick and posts one SWI. I2C completion also posts that SWI. At 100 kHz a register read clocks two address bytes, a register index and the payload at nine clocks per byte. A 32-byte cell read takes approximately 3.15 ms on the wire before clock stretching and START/STOP overhead. The driver returns while the transfer is pending.

| Path | Budget or calculated time | How to verify |
| --- | --- | --- |
| One SWI invocation | 1 ms elapsed budget, including preemption | Frame A7 publishes the maximum SYSTIM TIME1U delta since boot. |
| One 100 ms measurement cycle | Four reads of 2, 32, 2 and 2 bytes total about 4.50 ms on the wire. A slow cycle adds 6-, 18- and 8-byte reads, about 3.69 ms. | Compare completed cycle counts against MCU tick uptime across successive A7 frames. |
| Transfer deadline | 5 ticks to cancel and 2 further ticks for a missing callback | Task-level reopen runs on a subsequent 333 ms timer pass. Stretching and scheduling add latency. |
| One BLE timer pass | One 20-byte notification attempt. Four ordinary frames take 1.332 s. After four health frames, four additional 333 ms slots report RTOS memory and GAP disconnect diagnostics, model outputs, thermistors and the AFE fault map. Commands and threshold replies consume slots. | A7 reports notification API failures. Measure callback wall time and interrupt latency on the board. |
| MATLAB SOC and state machine | One V002 state chart and V003 SOC step per completed 100 ms acquisition cycle | Peak SWI telemetry includes both soft-float steps. Board measurement is pending. |

Peak SWI duration excludes time queued before dispatch. An MCU reset clears the peak and the completed-cycle count. Simulated current in A7 is generated from the MCU RTC (8 microsecond counts), independently of the acquisition tick and AFE. It has no input into protection or SOC. All fields in a cell/status set use one captured reading.

The Release map of firmware 0.6.2 (`14_test`) uses 29,093 bytes of SRAM, including the 17,152-byte shared FreeRTOS heap. The target is 28,672 bytes, 421 bytes below this LTO build (for the comparison; see `MEMORY_AND_NVM_REPORT.md`). Prior board measurements informed the heap size. Resource use during a live connection on this image still needs measurement, especially during reconnect, threshold saves and hourly checkpoints. A8 reports live heap, minimum free heap and the BLE application task stack watermark. The NVS linker reservation covers 0x73000 through 0x75FFF inclusive, six 2 KiB pages on this target. Application FLASH ends at the start of that reservation.

Host fault injection uses the production sequencer with driver responses supplied by the test. The physical bus recovery waveform, interrupt latency, core voltage regulator operation and 60-minute connected run require the dev board.

The board inputs use tracker wiring on the dev-board header. SW1 on DIO2 is active low and debounced for three 10 ms ticks. The DIO5 interrupt counts falling edges on the open-drain ALERT line. The count is since MCU boot and does not identify a fault cause.

Usage accounting runs in the BLE task from the 48-bit RTC. The new record uses customer NV ID +1 and stores a CRC-protected whole-second count once per accumulated hour. Missing records start at zero. Unreadable records suspend writes for that boot. A power loss can discard the uncheckpointed part of the current hour.

## BLE pacing and sleep

The TI 9.23 BLEAppUtil periodic timer helper in this build assigns a Boolean to the ClockP reload interval. With its 1 us tick this schedules the first event at 333 ms and subsequent events one tick apart. Main uses a static ClockP instance with both intervals set to 333 ms. Its interrupt queues at most one outstanding BLE application callback. A busy queue or a delayed callback does not create a backlog of telemetry. Each service pass can attempt one 20-byte notification. A rejected frame can be retried on the next two passes.

The MATLAB chart counts down 1,200 valid standby steps, nominally 120 s. When the counter expires, BLE is disconnected and balancing is inactive, it may enter Sleep (11). Reconnect, a nonzero button hold, or a sufficiently large filtered voltage change returns it to Standby (0). The countdown can expire while connected, so sleep can follow promptly after a disconnect. This chart state does not issue radio, AFE shutdown or regulator commands.

The BQ76952 has its own sleep control. Main sends volatile SLEEP_DISABLE after AFE setup and monitors Battery Status register 0x12. The GUI decodes bit 15 (currently sleeping) and bit 2 (sleep allowed) in the existing telemetry. The CC2340 uses the TI standby policy with tickless idle. The 10 ms tick is a ClockP timer: it runs on the SysTimer while awake, and before standby the Power driver arms RTC channel 0 (low-frequency clock) for the next deadline, so the MCU enters standby between ticks whenever the next event is more than about 0.5 ms away (PowerCC23X0_TOTALTIMESTANDBY). The I2C driver blocks standby only while a transfer is in flight. TI's GPIO driver enables standby wake-up (IOC WUENSB) on every input pin, so enabled inputs can wake the MCU. SW1 stays armed in low power and the core explicitly parks ALERT.

## Low power (state chart in Sleep, no central connected)

| | Awake | Low power |
| --- | --- | --- |
| AFE readings | every 100 ms | every 5 s, everything each time |
| BQ76952 | NORMAL (SLEEP_DISABLE) | SLEEP allowed (SLEEP_ENABLE, 24..41 uA per TRM 7.3) |
| MCU between readings | 10 ms ClockP tick | one ClockP timeout to the next reading, standby |
| BLE task service | 333 ms | 2 s |
| Advertising | 100 ms, payload at most every 2 s | 1285 ms, payload at most every 5 s (each reading) |

In SLEEP the BQ76952 keeps its comparator protections, measures voltages and temperatures every Power:Sleep:Voltage Time (default 5 s), and returns to NORMAL by itself on a protection fault, current, or a charger (PACK above top of stack). The board reads it at the same 5 s rate, so the state chart still sees charge and discharge through the voltage slope; the model wrapper judges sample gaps against the current period and re-seeds once when the period changes (generated code unchanged). Leaving low power: the chart leaves Sleep (button, connection, voltage slope) or a central connects; SW1 and any BLE task request wake the core at once.

Faults: low power follows the chart whatever the AFE reports (user, 2026-12-03): staying awake would drain a pack that may already be undervoltage. The BQ76952's own protections keep working in SLEEP, and the 5 s readings still record faults in the fault log and the advertising fault flag (a buzzer pattern can follow later). ALERT is not used in low power: the pin is parked (interrupt off, input buffer off, no pull), so it neither wakes the MCU nor draws pull-up current while the AFE holds it low; its SysConfig setting is restored on waking. The engine clears the latched Alarm Status bits it has read (writing 1s to 0x62), so the AFE can release ALERT when no other enabled flag is holding it low. Several alarms can share one falling edge.

Not measured yet: board current in low power; the AFE's own SLEEP current is the floor (24..41 uA). Measure on the bench before relying on a figure.

For a timed board test, run `python tools/bms_compact_cli.py --seconds 3600`. It reports host-observed frame gaps, board-reported minimum free heap and the last observed AFE cycle. A disconnect, no frames or a gap over five seconds fails the continuous-stream check. Watch successive health frames to verify that the AFE cycle advances independently of BLE.

## Inspecting telemetry

From the project root, run `python -m tools.bms_dashboard` for live measurements and fault/recovery diagnostics, or `python tools/bms_compact_gui.py` for protection settings and raw packet capture. Opening a connection wakes the firmware. To observe disconnected operation, watch the advertising summary without connecting. A measurement set is assembled from three sequenced 20-byte notifications. The AFE completion count measures successful host acquisition cycles; a completed I2C read alone does not prove the ADC made a new conversion.

The CC2340 uses the TI radio interrupt priorities. The I2C and ClockP hardware handlers can preempt the software interrupt. The BMS sequencer shares the lowest logical SwiP priority with I2C completion and starts the next transfer after the callback returns. Runtime interrupt latency still requires a board trace.

The tracker schematic notes list BQ76952 RST_SHUT, LD and PACK as unconnected. They have no CC2340 GPIO assignment. Check the populated board against TI's unused-pin recommendations; firmware cannot establish a voltage on an unconnected AFE pin. See [BQ76952 datasheet, table 16-3](https://www.ti.com/lit/ds/symlink/bq76952.pdf) and [TRM, section 7.3](https://www.ti.com/lit/ug/sluuby2b/sluuby2b.pdf).
