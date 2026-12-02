# Firmware timing and memory

The LGPT interrupt increments the 10 ms tick and posts one SWI. I2C completion also posts that SWI. At 100 kHz a register read clocks two address bytes, a register index and the payload at nine clocks per byte. A 32-byte cell read takes approximately 3.15 ms on the wire before clock stretching and START/STOP overhead. The driver returns while the transfer is pending.

| Path | Budget or calculated time | How to verify |
| --- | --- | --- |
| One SWI invocation | 1 ms elapsed budget, including preemption | Frame A7 publishes the maximum SYSTIM TIME1U delta since boot. |
| One 100 ms measurement cycle | Four reads of 2, 32, 2 and 2 bytes total about 4.50 ms on the wire. A slow cycle adds 6-, 18- and 8-byte reads, about 3.69 ms. | Compare completed cycle counts against MCU tick uptime across successive A7 frames. |
| Transfer deadline | 5 ticks to cancel and 2 further ticks for a missing callback | Task-level reopen runs on a subsequent 333 ms timer pass. Stretching and scheduling add latency. |
| One BLE timer pass | One 20-byte notification attempt. Four ordinary frames take 1.332 s. After four health frames, four additional 333 ms slots report RTOS memory and GAP disconnect diagnostics, model outputs, thermistors and the AFE fault map. Commands and threshold replies consume slots. | A7 reports notification API failures. Measure callback wall time and interrupt latency on the board. |
| MATLAB SOC and state machine | One V002 state chart and V003 SOC step per completed 100 ms acquisition cycle | Peak SWI telemetry includes both soft-float steps. Board measurement is pending. |

Peak SWI duration excludes time queued before dispatch. An MCU reset clears the peak and the completed-cycle count. Simulated current in A7 is generated from the MCU RTC (8 microsecond counts), independently of the LGPT acquisition tick and AFE. It has no input into protection or SOC. All fields in a cell/status set use one captured reading.

The baseline Release map used 33,346 bytes of SRAM. The FreeRTOS heap reserves 21,840 bytes of that total. Static allocation does not establish the lowest free heap or unused stack during a live connection. The requested SRAM budget is 28,672 bytes. The NVS linker reservation covers 0x73000 through 0x75FFF inclusive, six 2 KiB pages on this target. Application FLASH ends at the start of that reservation.

Host fault injection uses the production sequencer with driver responses supplied by the test. The physical bus recovery waveform, interrupt latency, core voltage regulator operation and 60-minute connected run require the dev board.

The board inputs use tracker wiring on the dev-board header. SW1 on DIO2 is active low and debounced for three 10 ms ticks. The DIO5 interrupt counts falling edges on the open-drain ALERT line. The count is since MCU boot and does not identify a fault cause.

Usage accounting runs in the BLE task from the 48-bit RTC. The new record uses customer NV ID +1 and stores a CRC-protected whole-second count once per accumulated hour. Missing records start at zero. Unreadable records suspend writes for that boot. A power loss can discard the uncheckpointed part of the current hour.
