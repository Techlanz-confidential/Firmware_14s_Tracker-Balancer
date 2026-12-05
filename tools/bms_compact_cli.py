"""Read the BMS compact telemetry (3_BLE/bms_telemetry.h) and send threshold commands.

    python tools/bms_compact_cli.py                      # scan, connect to VouwlBatt, print frames
    python tools/bms_compact_cli.py --mac F0:10:A5:D0:C9:54
    python tools/bms_compact_cli.py --read-thresholds
    python tools/bms_compact_cli.py --set 0 4250         # field id, value (see FIELDS)
    python tools/bms_compact_cli.py --defaults

Needs: pip install bleak
"""
import argparse
import asyncio
import struct
import time

from bleak import BleakClient, BleakScanner

UUID_DATA = "0000fff4-0000-1000-8000-00805f9b34fb"
UUID_CMD = "0000fff3-0000-1000-8000-00805f9b34fb"

FIELDS = ["covTripMv", "covClearMv", "cuvTripMv", "cuvClearMv", "covDelayMs", "cuvDelayMs",
          "fullChargeMv", "otTripDc", "otClearDc", "utTripDc", "utClearDc", "cellMap"]
SIGNED = {"otTripDc", "otClearDc", "utTripDc", "utClearDc"}
STATES = {0: "IDLE", 1: "PROBE", 2: "CONFIG", 3: "VERIFY", 4: "RUN", 5: "RECOVER", 6: "BACKOFF", 7: "WAKE"}
CHART_STATES = {0: "Standby", 2: "Discharge", 3: "Charge", 5: "Configuration confirmation",
                6: "OTA update", 11: "Sleep", 12: "Storage"}
ERRORS = {0: "none", 1: "NACK", 2: "timeout", 3: "bus", 4: "device id", 5: "no echo", 6: "checksum",
          7: "CONFIG_UPDATE", 8: "verify mismatch", 9: "sealed", 10: "driver"}
SOURCES = {0: "none", 1: "NVM", 2: "defaults", 3: "defaults (NOT stored)"}
RESULTS = {0: "ok", 1: "bad length", 2: "bad field id", 3: "out of range", 4: "NVM write failed", 5: "unknown command"}


def cc2_text(current_ma):
    """Pack current, + charging: amps from 1 A up, else mA."""
    return f"{current_ma / 1000:+.2f} A" if abs(current_ma) >= 1000 else f"{current_ma:+g} mA"


def dio23_text(high):
    """DIO23 charge cut-off: boots Low (charging allowed), High cuts charging."""
    return "High · charging cut off" if high else "Low · charging allowed"


def decode(frame, state):
    """One 20-byte frame into the running state; returns a line to print or None."""
    if len(frame) != 20:
        return None
    kind, seq = frame[0], frame[1]
    if kind == 0xB0:
        mean, model_input, slope, voltage, ticks, flags, exit_reason = struct.unpack_from("<fffHHBB", frame, 2)
        valid = bool(flags & 0x80)
        state.update(mean_cell_v=mean if valid else None, soc_input_v=model_input if valid else None,
                     chart_input_v=voltage / 10000 if valid else None, chart_slope_v_s=slope if valid else None,
                     model_interval_ms=ticks * 10 if valid and ticks else None, model_sample_valid=valid,
                     input_seq=seq, input_chart_state=flags & 0x0F, input_ready=bool(flags & 0x40),
                     last_charge_exit=exit_reason)
        return f"Model input {model_input:.6f} V · step {ticks * 10} ms" if valid else "Model sample invalid"
    if kind == 0xB2:
        # Regulator OTP provisioning report (provisioning images only).
        state.update(otp_mode=frame[2], otp_outcome=frame[3], otp_battery_status=frame[4] | (frame[5] << 8),
                     otp_reg0_before=frame[6], otp_reg12_before=frame[7], otp_reg0_after=frame[8],
                     otp_reg12_after=frame[9], otp_check=frame[10], otp_write=frame[13], otp_flags=frame[16])
        return (f"OTP {'TRIAL' if frame[2] == 1 else 'BURN'}: outcome {frame[3]} | REG0 0x{frame[6]:02X}->0x{frame[8]:02X}"
                f" REG12 0x{frame[7]:02X}->0x{frame[9]:02X} | check 0x{frame[10]:02X} write 0x{frame[13]:02X}"
                f" | flags 0x{frame[16]:02X}")
    if kind == 0xB3:
        gained, raw, unit, high = struct.unpack_from("<IhBB", frame, 2)
        current = raw * (0.1, 1, 10, 100)[unit - 1] if 1 <= unit <= 4 else None
        # CC2 Current: + charging; 10 mA userA after configuration (+-327 A, TRM Table 4-3).
        display = cc2_text(current) if current is not None else f"{raw} counts (scale unknown)"
        state.update(soc_gained_pct=gained, cc2_ma=current, cc2_display=display, dio23=dio23_text(bool(high)))
        return f"SOC gained {gained}% | CC2 {display} | DIO23 {state['dio23']}"
    if kind == 0xB1:
        # MATLAB V003 cycle_count chart: count, capacity sum (+0.25 per SOC % change, a cycle at 50).
        count, capacity, steps, cycle, chart, flags = struct.unpack_from("<ffIIBB", frame, 2)
        partial = capacity / 50 if chart == 1 else 0.0  # reset state retains the previous sum
        state.update(partial_cycles=partial, matlab_cycle_count=count, matlab_capacity_sum=capacity, model_steps=steps,
                     matlab_cycle_afe_cycle=cycle, matlab_cycle_state=chart, matlab_cycle_valid=bool(flags & 1))
        return f"MATLAB partial cycles {partial:.3f} · cycle count {count:g} · capacity sum {capacity:g}/50 · model steps {steps}"
    if kind == 0xAF:
        # AFE DASTATUS5: max/min cell, delta V, cell sum (read on the AFE's 1 s slow cycle).
        high, low, delta, total, cycle = struct.unpack_from("<hhHII", frame, 2)
        flags = frame[16]
        state.update(afe_max_mv=high if flags & 1 else None, afe_min_mv=low if flags & 1 else None,
                     afe_delta_mv=delta if flags & 1 else None, afe_cell_sum_mv=total if flags & 1 else None,
                     cell_stats_cycle=cycle, model_steps_24=int.from_bytes(frame[17:], "little") if flags & 4 else None)
        if not flags & 0x01:
            state["cell_delta"] = "Awaiting first AFE sample"
        elif not flags & 0x02:
            state["cell_delta"] = f"{delta} mV (AFE cell map not verified: may include unused inputs)"
        else:
            state["cell_delta"] = f"{delta} mV · max {high / 1000:.3f} V · min {low / 1000:.3f} V"
        state["cell_sum"] = f"{total / 1000:.2f} V" if flags & 0x01 else "—"
        state["cell_delta_valid"] = (flags & 0x03) == 0x03
        return f"Cell delta (AFE): {state['cell_delta']} · cell sum {state['cell_sum']} (cycle {cycle})"
    if kind == 0xAB:
        active, latched, cycle = struct.unpack_from("<III", frame, 2)
        names = {0: "COV", 1: "CUV", 8: "die overtemperature", 9: "host watchdog",
                 10: "VREF", 11: "VSS", 12: "TS protection", 13: "open-wire indication",
                 14: "sealed", 15: "power-on reset", 28: "other permanent failure"}
        def describe(mask):
            return ", ".join(name for bit, name in names.items() if mask & (1 << bit)) or "none"
        state["afe_fault_map"] = (f"Sample {cycle}: {describe(active)} | since boot: {describe(latched)}"
                                  if cycle else "Awaiting first fault sample")
        return state["afe_fault_map"]
    if kind == 0xAA:
        samples = struct.unpack_from("<6h", frame, 2)
        pins = ("TS1", "TS2", "TS3", "CFETOFF", "DFETOFF", "DCHG")
        state.update(ntc_mask=frame[14], ntc_cycle=int.from_bytes(frame[16:], "little"),
                     ntc_raw={f"{pin}_deci_c": value for pin, value in zip(pins, samples)})
        labels = []
        for i, (name, dc) in enumerate(zip(pins, samples)):
            if i == 1:
                value = "disabled"
            elif not frame[14] & (1 << i):
                value = "unavailable"
            elif dc <= -450:
                value = "open"
            elif dc >= 1400:
                value = "short"
            else:
                value = f"{dc / 10:.1f} °C"
            labels.append(f"{name} {value}")
        names = ("AFE retry", "I2C recovery", "BLE notify error", "usage storage")
        def faults(mask):
            return ", ".join(name for bit, name in enumerate(names) if mask & (1 << bit)) or "none"
        state["peripheral_faults"] = f"Active: {faults(frame[15])} | since boot: {faults(frame[15] >> 4)}"
        state["thermistors"] = " · ".join(labels)
        return state["thermistors"] + " | " + state["peripheral_faults"]
    if kind == 0xA9:
        soc, estimator, battery, ready, cycle = struct.unpack_from("<BBBBI", frame, 2)
        state.update(soc=soc, estimator=estimator, battery_state=battery, model_ready=bool(ready))
        state["chart_label"] = f"{CHART_STATES.get(battery, 'Unknown')} ({battery})"
        alerts, held = struct.unpack_from("<IH", frame, 10)
        usage = struct.unpack_from("<I", frame, 16)[0]
        state.update(model_cycle=cycle, alert_edges=alerts, button_seconds=held, usage_seconds=usage)
        value = f"{soc}%" if ready else "awaiting valid samples"
        return f"Sample {cycle} | SOC {value} | estimator {estimator} | battery chart state {state['chart_label']} | ALERT edges {alerts}, SW1 held {held} s | usage counter {usage} s"
    if kind == 0xA8:
        free, lowest, stack, drops, reason, reset = struct.unpack_from("<IIHHBxI", frame, 2)
        state.update(usage_status=frame[15], heap_free=free, heap_min=lowest, stack_min=stack, drops=drops,
                     disconnect_reason=reason, reset_register=reset)
        last = f"0x{reason:02X}" if drops else "none"
        return (f"RTOS heap {free} B free, minimum {lowest} B | BLE app stack minimum {stack} B"
                f" | disconnects {drops}, last reason {last} | reset register 0x{reset:08X}")
    if kind == 0xA7:
        # [14..15]: pack current (CC2), signed 10 mA, + charging; 0x8000 = not measured (every ~2 s set).
        ms, cycles, peak, current10, refused = struct.unpack_from("<IIIhI", frame, 2)
        state.update(uptime_ms=ms, cycles=cycles, peak_us=peak, notify_failures=refused)
        if current10 != -32768:
            state.update(cc2_ma=current10 * 10, cc2_display=cc2_text(current10 * 10))
        current = state["cc2_display"] if current10 != -32768 else "not measured yet"
        return (f"MCU {ms} ms | completed AFE cycles {cycles} | peak SWI {peak} us | current {current}"
                f" | notification failures {refused}")
    if kind == 0xA1:
        state["cells"] = list(struct.unpack_from("<8H", frame, 2))
        state["stack_mv"] = struct.unpack_from("<H", frame, 18)[0] * 10
        state["seq"] = seq
        state["cells_complete"] = False
    elif kind == 0xA2 and state.get("seq") == seq:
        state["cells"] = state.get("cells", [])[:8] + list(struct.unpack_from("<6H", frame, 2))
        die, batt, alarm = struct.unpack_from("<hHH", frame, 14)
        sleep = "Sleeping" if batt & (1 << 15) else "Awake"
        allowed = "allowed" if batt & (1 << 2) else "disabled"
        state["afe_sleep"] = f"{sleep} · autonomous sleep {allowed}"
        state["cells_complete"] = True
        state.update(die_c=die / 10, batt=batt, alarm=alarm)
    elif kind == 0xA3:
        if state.get("seq") != seq or not state.get("cells_complete"):
            return f"#{seq:3d} incomplete cell set"
        state.update(afe_state=STATES.get(frame[5], str(frame[5])), afe_error=ERRORS.get(frame[6], str(frame[6])))
        ss = frame[2:5]
        cfg = frame[7]
        applied, stored = struct.unpack_from("<HH", frame, 8)
        failed, up_lo, up_hi = struct.unpack_from("<HHH", frame, 14)
        cells = state.get("cells", [])
        used = [c for c in cells if c]
        return (f"#{seq:3d} cells {' '.join(str(c) for c in cells)} | stack {state.get('stack_mv', 0) / 1000:.2f} V"
                f" | min {min(used) if used else '-'} max {max(used) if used else '-'} mV"
                f" | die {state.get('die_c', '-')} C | batt 0x{state.get('batt', 0):04X} alarm 0x{state.get('alarm', 0):04X} | {state['afe_sleep']}"
                f"\n      safety A/B/C {ss[0]:02X} {ss[1]:02X} {ss[2]:02X} | AFE {STATES.get(frame[5], frame[5])}"
                f" err {ERRORS.get(frame[6], frame[6])} | config {'applied' if cfg & 1 else 'NOT applied'},"
                f" {'verified' if cfg & 2 else 'NOT verified'} | CRC applied 0x{applied:04X} stored 0x{stored:04X}"
                f" ({'match' if applied == stored else 'differ'}) | thresholds from {SOURCES.get(frame[12], frame[12])}"
                f" | I2C reopens {frame[13]} | failed reads {failed} | up {up_lo | (up_hi << 16)} s")
    elif kind in (0xA4, 0xA5):
        if kind == 0xA4:
            state["thr"] = {}
            state["thr_seq"] = seq
        elif state.get("thr_seq") != seq:
            return None
        first = 0 if kind == 0xA4 else 9
        count = 9 if kind == 0xA4 else 3
        for i in range(count):
            name = FIELDS[first + i]
            fmt = "<h" if name in SIGNED else "<H"
            state.setdefault("thr", {})[name] = struct.unpack_from(fmt, frame, 2 + 2 * i)[0]
        if kind == 0xA5:
            return "thresholds: " + ", ".join(f"{k}={v}" for k, v in state["thr"].items())
    elif kind == 0xA6:
        if frame[2] in (0x13, 0x14) and frame[3] == 0:
            state["epoch"] = struct.unpack_from("<Q", frame, 4)[0]
            return f"Board Unix seconds {state['epoch']}"
        return f"command 0x{frame[2]:02X}: {RESULTS.get(frame[3], frame[3])}"
    return None


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mac")
    ap.add_argument("--read-thresholds", action="store_true")
    ap.add_argument("--set", nargs=2, type=int, metavar=("FIELD_ID", "VALUE"))
    ap.add_argument("--defaults", action="store_true")
    ap.add_argument("--seconds", type=float, default=0, help="stop after this long (0 = until Ctrl+C)")
    args = ap.parse_args()

    address = args.mac
    if not address:
        device = await BleakScanner.find_device_by_name("VouwlBatt", timeout=10)
        if device is None:
            raise SystemExit("VouwlBatt not found")
        address = device.address

    state = {"frames": 0, "max_gap": 0.0}
    acknowledgements = asyncio.Queue()

    def on_frame(_sender, data):
        if len(data) != 20:
            return
        now = time.monotonic()
        state["max_gap"] = max(state["max_gap"], now - state["last"])
        state["last"] = now
        state["frames"] += 1
        if data[0] == 0xA6:
            acknowledgements.put_nowait((data[2], data[3]))
        line = decode(bytes(data), state)
        if line:
            print(time.strftime("%H:%M:%S"), line, flush=True)

    async with BleakClient(address, timeout=15) as client:
        print("connected", address)
        state["last"] = time.monotonic()
        await client.start_notify(UUID_DATA, on_frame)
        async def send_command(payload):
            await client.write_gatt_char(UUID_CMD, payload, response=True)
            command, result = await asyncio.wait_for(acknowledgements.get(), timeout=5)
            if command != payload[0] or result != 0:
                raise RuntimeError(f"Command {payload[0]:#04x} returned ACK {command:#04x}, result {result}")

        if args.read_thresholds:
            await send_command(bytes([0x10, 0, 0, 0]))
        if args.set:
            fid, value = args.set
            await send_command(bytes([0x11, fid]) + struct.pack("<h" if value < 0 else "<H", value))
        if args.defaults:
            await send_command(bytes([0x12, 0, 0, 0]))
        start = time.monotonic()
        while client.is_connected and (args.seconds == 0 or time.monotonic() - start < args.seconds):
            await asyncio.sleep(1)
            if time.monotonic() - state["last"] > 5:
                print(time.strftime("%H:%M:%S"), f"STALE: no frame for {time.monotonic() - state['last']:.0f} s", flush=True)
        if args.seconds > 0:
            max_gap = max(state["max_gap"], time.monotonic() - state["last"])
            print(f"Received {state['frames']} frames; longest silence {max_gap:.1f} s; "
                  f"minimum free heap {state.get('heap_min', 'unreported')} B; "
                  f"last AFE cycle {state.get('cycles', 'unreported')}.")
            if not client.is_connected or state["frames"] == 0 or max_gap > 5:
                raise SystemExit("Continuous BLE telemetry check failed.")
        print("link lost" if not client.is_connected else "done")


if __name__ == "__main__":
    asyncio.run(main())
