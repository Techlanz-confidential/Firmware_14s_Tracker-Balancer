"""Live compact BMS telemetry monitor. Run with python tools/bms_compact_gui.py."""
import asyncio
import time
import struct
import csv
from datetime import datetime
import tkinter as tk
from tkinter import ttk, filedialog

from bleak import BleakClient, BleakScanner
from bms_compact_cli import UUID_DATA, UUID_CMD, ALL_FIELDS, SIGNED, RESULTS, decode, dio23_text


class Monitor:
    def __init__(self, root):
        self.root = root
        root.title("BMS telemetry")
        panel = ttk.Frame(root, padding=12)
        panel.pack(fill="both", expand=True)
        panel.columnconfigure(1, weight=1)
        ttk.Label(panel, text="Device address (optional)").grid(row=0, column=0, sticky="w")
        self.address = ttk.Entry(panel, width=24)
        self.address.grid(row=0, column=1, sticky="ew")
        self.button = ttk.Button(panel, text="Connect", command=self.toggle)
        self.button.grid(row=0, column=2)
        self.rows = {}
        for row, key in enumerate(("Connection", "AFE sampling", "Cells (mV)", "Pack", "SOC", "Battery chart state", "AFE sleep status", "Temperature", "Thermistors", "Peripheral faults", "AFE fault map", "Board UTC", "Usage counter",
                                   "Current (CC3)", "CC3 raw", "Cycles", "Partial cycles", "DIO23", "MCU uptime", "AFE cycles",
                                   "Notification failures", "Last disconnect",
                                   "Reset register"), start=1):
            ttk.Label(panel, text=key).grid(row=row, column=0, sticky="nw", padx=(0, 12), pady=2)
            self.rows[key] = tk.StringVar(value="—")
            ttk.Label(panel, textvariable=self.rows[key], wraplength=520).grid(
                row=row, column=1, columnspan=2, sticky="w")
        settings = ttk.LabelFrame(panel, text="Protection settings", padding=6)
        settings.grid(row=len(self.rows) + 1, column=0, columnspan=3, sticky="ew")
        self.field = ttk.Combobox(settings, values=ALL_FIELDS, state="readonly", width=18)
        self.field.current(0)
        self.field.grid(row=0, column=0)
        self.field.bind("<<ComboboxSelected>>", lambda _: self.show_value())
        self.value = ttk.Entry(settings, width=10)
        self.value.grid(row=0, column=1)
        ttk.Button(settings, text="Read settings", command=lambda: self.request(False)).grid(row=0, column=2)
        ttk.Button(settings, text="Save field", command=lambda: self.request(True)).grid(row=0, column=3)
        self.settings_status = tk.StringVar(value="Read settings before editing.")
        ttk.Label(settings, textvariable=self.settings_status).grid(row=1, column=0, columnspan=4, sticky="w")
        self.log_file = None
        self.log_writer = None
        self.log_button = ttk.Button(panel, text="Start PC log", command=self.toggle_log)
        self.log_button.grid(row=len(self.rows) + 2, column=0, sticky="w")
        self.log_status = tk.StringVar()
        ttk.Label(panel, textvariable=self.log_status).grid(row=len(self.rows) + 2, column=1, columnspan=2, sticky="w")
        ttk.Button(panel, text="Sync board clock", command=self.request_clock).grid(
            row=len(self.rows) + 3, column=0, sticky="w")
        ttk.Button(panel, text="Find my battery", command=self.request_find).grid(
            row=len(self.rows) + 3, column=1, sticky="w")
        for level, label in enumerate(("Allow charging (DIO23 Low)", "Cut off charging (DIO23 High)")):
            ttk.Button(panel, text=label, command=lambda value=level: self.request_mos(value)).grid(
                row=len(self.rows) + 4, column=level, sticky="w")
        self.client = None
        self.operation = None
        self.ack = None
        self.read_done = None
        self.closing = False
        self.session = None
        self.connected = False
        self.state = {}
        self.last_frame = self.last_cycle = None
        self.rows["Connection"].set("Disconnected")
        root.protocol("WM_DELETE_WINDOW", self.close)

    def stop_log(self):
        if self.log_file:
            self.log_file.close()
        self.log_file = self.log_writer = None
        self.log_button.configure(text="Start PC log")

    def toggle_log(self):
        if self.log_file:
            self.stop_log()
            self.log_status.set("Capture closed")
            return
        path = filedialog.asksaveasfilename(parent=self.root, defaultextension=".csv",
                                           filetypes=[("CSV capture", "*.csv")])
        if not path:
            return
        try:
            self.log_file = open(path, "w", encoding="utf-8", newline="")
            self.log_writer = csv.writer(self.log_file)
            self.log_writer.writerow(("host_time", "event", "frame_hex", "decoded"))
            self.log_button.configure(text="Stop PC log")
            self.capture("capture started")
            self.log_status.set(path)
        except OSError as exc:
            self.stop_log()
            self.log_status.set(str(exc))

    def capture(self, event, data=b"", decoded=""):
        if self.log_writer:
            try:
                self.log_writer.writerow((datetime.now().astimezone().isoformat(timespec="milliseconds"),
                                          event, data.hex(), decoded or ""))
                self.log_file.flush()
            except OSError as exc:
                self.stop_log()
                self.log_status.set(str(exc))

    def request_clock(self):
        if self.connected and (self.operation is None or self.operation.done()):
            self.operation = asyncio.create_task(self.sync_clock())

    async def sync_clock(self):
        try:
            await self.send_settings(struct.pack("<BQ", 0x13, int(time.time())))
        except (asyncio.TimeoutError, OSError, RuntimeError) as exc:
            self.rows["Board UTC"].set(f"Sync failed ({exc})")
        finally:
            self.ack = None

    def show_value(self):
        current = self.state.get("thr", {}).get(self.field.get())
        self.value.delete(0, tk.END)
        if current is not None:
            self.value.insert(0, str(current))

    def request(self, save):
        if not self.connected or self.client is None:
            self.settings_status.set("Connect to the board first.")
            return
        if self.operation is None or self.operation.done():
            self.operation = asyncio.create_task(self.settings_command(save))

    def request_find(self):
        if self.connected and (self.operation is None or self.operation.done()):
            self.operation = asyncio.create_task(self.find_battery())

    async def find_battery(self):
        """0x1D 01: REG2 on and the buzzer for 10 s."""
        try:
            await self.send_settings(bytes((0x1D, 1, 0, 0)))
            self.settings_status.set("Find my battery: REG2 on and buzzer for 10 s.")
        except Exception as exc:
            self.settings_status.set(f"Find my battery failed ({exc})")
        finally:
            self.ack = None

    def request_mos(self, level):
        if self.connected and (self.operation is None or self.operation.done()):
            self.operation = asyncio.create_task(self.set_mos(level))

    async def set_mos(self, level):
        try:
            await self.send_settings(bytes((0x1B, level, 0, 0)))
            self.rows["DIO23"].set(dio23_text(bool(level)))
        except Exception as exc:
            self.rows["DIO23"].set(f"Command failed ({exc})")
        finally:
            self.ack = None

    async def settings_command(self, save):
        try:
            if save:
                name = self.field.get()
                if not self.state.get("thr"):
                    self.settings_status.set("Read the board settings first.")
                    return
                if name not in self.state["thr"]:
                    self.settings_status.set("Current protections require a current-sense build.")
                    return
                value = int(self.value.get(), 0)
                if value == self.state["thr"][name]:
                    self.settings_status.set("Value already saved.")
                    return
                payload = bytes((0x11, ALL_FIELDS.index(name))) + struct.pack("<h" if name in SIGNED else "<H", value)
                await self.send_settings(payload)
            self.read_done = asyncio.get_running_loop().create_future()
            await self.send_settings(bytes((0x10, 0, 0, 0)))
            await asyncio.wait_for(self.read_done, 5)
            self.show_value()
            self.settings_status.set("Staged: hold SW1 for 3 s within 12 s (production firmware), then press Read."
                                     if save else "Settings read back from board.")
        except (ValueError, struct.error):
            self.settings_status.set("Enter a valid integer for this field.")
        except asyncio.TimeoutError:
            self.settings_status.set("Board response timed out. Read settings to verify.")
        except Exception as exc:
            self.settings_status.set(str(exc))
        finally:
            self.ack = None
            self.read_done = None

    async def send_settings(self, payload):
        self.ack = asyncio.get_running_loop().create_future()
        await self.client.write_gatt_char(UUID_CMD, payload, response=True)
        cmd, result = await asyncio.wait_for(self.ack, 5)
        if cmd != payload[0] or result != 0:
            raise RuntimeError(RESULTS.get(result, f"Unexpected response {result}"))

    def close(self):
        self.closing = True
        self.stop_log()
        if self.session:
            self.session.cancel()

    def toggle(self):
        if self.session:
            self.session.cancel()
        else:
            self.session = asyncio.create_task(self.connect(self.address.get().strip()))

    async def connect(self, address):
        self.button.configure(text="Cancel")
        try:
            self.rows["Connection"].set("Connecting" if address else "Scanning for VouwlBatt")
            target = address or await BleakScanner.find_device_by_name("VouwlBatt", timeout=10)
            if not target:
                self.rows["Connection"].set("VouwlBatt not found")
                return
            dropped = asyncio.Event()
            async with BleakClient(target, disconnected_callback=lambda _: dropped.set()) as client:
                self.state = {}
                self.last_frame = self.last_cycle = None
                for value in self.rows.values():
                    value.set("—")
                await client.start_notify(UUID_DATA, self.receive)
                self.client = client
                self.connected = True
                self.capture("subscribed")
                self.button.configure(text="Disconnect")
                self.rows["Connection"].set("Connected · waiting for telemetry")
                await dropped.wait()
                self.capture("link lost")
                self.rows["Connection"].set("Link lost · showing last received values")
        except asyncio.CancelledError:
            self.capture("disconnect requested")
            self.rows["Connection"].set("Disconnected")
        except Exception as exc:
            self.capture("connection error", decoded=str(exc))
            self.rows["Connection"].set(f"Connection error · {exc}")
        finally:
            self.client = None
            if self.operation and not self.operation.done():
                self.operation.cancel()
            self.settings_status.set("Read settings after connecting.")
            self.connected = False
            self.button.configure(text="Connect")
            self.session = None

    def receive(self, _sender, data):
        if len(data) != 20:
            return
        now = time.monotonic()
        prev = self.state.get("cycles")
        decoded = decode(data, self.state)
        self.capture("notification", data, decoded)
        if data[0] == 0xA6 and data[2] in (0x13, 0x14) and data[3] == 0:
            from datetime import timezone
            stamp = self.state["epoch"]
            if 0 < stamp <= 253402300799:
                self.rows["Board UTC"].set(datetime.fromtimestamp(stamp, timezone.utc).isoformat())
        if data[0] == 0xA6 and self.ack and not self.ack.done():
            self.ack.set_result((data[2], data[3]))
        if data[0] == 0xA5 and decoded and self.read_done and not self.read_done.done():
            self.read_done.set_result(True)
        self.last_frame = now
        s = self.state
        if data[0] == 0xA7:
            if s["cycles"] and s["cycles"] != prev:
                self.last_cycle = now
            self.rows["MCU uptime"].set(f"{s['uptime_ms'] / 1000:.2f} s")
            self.rows["AFE cycles"].set(str(s["cycles"]))
            self.rows["Notification failures"].set(str(s["notify_failures"]))
            if int.from_bytes(bytes(data[14:16]), "little", signed=True) != -32768:  # current every set
                self.rows["Current (CC3)"].set(s["current_display"])
        elif data[0] == 0xAB:
            self.rows["AFE fault map"].set(s["afe_fault_map"])
        elif data[0] == 0xB1:
            self.rows["Cycles"].set(f"{s['matlab_cycle_count']:g}")
            self.rows["Partial cycles"].set(f"{s['partial_cycles']:.3f}")
        elif data[0] == 0xB3:
            if "current_display" in s:
                self.rows["Current (CC3)"].set(s["current_display"])
            self.rows["DIO23"].set(s["dio23"])
        elif data[0] == 0xB4:
            if "current_display" in s:
                self.rows["Current (CC3)"].set(s["current_display"])
            self.rows["CC3 raw"].set(s["cc3_raw"])
        elif data[0] == 0xAA:
            self.rows["Peripheral faults"].set(s["peripheral_faults"])
            self.rows["Thermistors"].set(s["thermistors"])
        elif data[0] == 0xA9:
            status = {0: "hourly checkpoint", 1: "record unreadable; counting this boot",
                      2: "checkpoint write failed"}.get(s.get("usage_status"), "storage status unknown")
            self.rows["Usage counter"].set(f"{s['usage_seconds'] / 3600:.2f} h ({status})")
            self.rows["SOC"].set(f"{s['soc']}%" if s["model_ready"] else "Awaiting valid samples")
            self.rows["Battery chart state"].set(s["chart_label"] if s["model_ready"] else "Awaiting valid samples")
        elif data[0] == 0xA8:
            self.rows["Last disconnect"].set(
                f"0x{s['disconnect_reason']:02X} · {s['drops']} since boot" if s["drops"] else "None since boot")
            self.rows["Reset register"].set(f"0x{s['reset_register']:08X}")
        elif data[0] == 0xA3 and s.get("cells_complete") and s.get("seq") == data[1]:
            self.rows["AFE sleep status"].set(s["afe_sleep"])
            self.rows["Cells (mV)"].set("  ".join(str(v) for v in s["cells"]))
            self.rows["Pack"].set(f"{s['stack_mv'] / 1000:.2f} V")
            self.rows["Temperature"].set(f"{s['die_c']:.1f} °C (AFE die)")

    def refresh(self):
        if not self.connected or self.last_frame is None:
            return
        now = time.monotonic()
        age = now - self.last_frame
        self.rows["Connection"].set(f"Connected · last frame {age:.1f} s ago")
        if age >= 8:
            label = "Unknown · telemetry interrupted"
        elif self.last_cycle is None:
            label = "Awaiting completed cycle"
        else:
            elapsed = now - self.last_cycle
            label = (f"No cycle advance observed for {elapsed:.1f} s" if elapsed >= 8
                     else f"Cycle advance observed {elapsed:.1f} s ago")
        self.rows["AFE sampling"].set(label)


async def main():
    root = tk.Tk()
    monitor = Monitor(root)
    while not monitor.closing:
        root.update()
        monitor.refresh()
        await asyncio.sleep(0.05)
    if monitor.session:
        await asyncio.gather(monitor.session, return_exceptions=True)
    root.destroy()


if __name__ == "__main__":
    asyncio.run(main())
