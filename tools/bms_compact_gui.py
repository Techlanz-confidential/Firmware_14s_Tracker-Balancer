"""Live compact BMS telemetry monitor. Run with python tools/bms_compact_gui.py."""
import asyncio
import time
import tkinter as tk
from tkinter import ttk

from bleak import BleakClient, BleakScanner
from bms_compact_cli import UUID_DATA, decode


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
        for row, key in enumerate(("Connection", "AFE sampling", "Cells (mV)", "Pack", "SOC", "Battery chart state", "Temperature", "Thermistors", "Board inputs", "Usage counter",
                                   "Simulated current", "MCU uptime", "AFE cycles", "Peak SWI",
                                   "Heap", "BLE app stack", "Notification failures", "Last disconnect",
                                   "Reset register"), start=1):
            ttk.Label(panel, text=key).grid(row=row, column=0, sticky="nw", padx=(0, 12), pady=2)
            self.rows[key] = tk.StringVar(value="—")
            ttk.Label(panel, textvariable=self.rows[key], wraplength=520).grid(
                row=row, column=1, columnspan=2, sticky="w")
        self.closing = False
        self.session = None
        self.connected = False
        self.state = {}
        self.last_frame = self.last_cycle = None
        self.rows["Connection"].set("Disconnected")
        root.protocol("WM_DELETE_WINDOW", self.close)

    def close(self):
        self.closing = True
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
                self.connected = True
                self.button.configure(text="Disconnect")
                self.rows["Connection"].set("Connected · waiting for telemetry")
                await dropped.wait()
                self.rows["Connection"].set("Link lost · showing last received values")
        except asyncio.CancelledError:
            self.rows["Connection"].set("Disconnected")
        except Exception as exc:
            self.rows["Connection"].set(f"Connection error · {exc}")
        finally:
            self.connected = False
            self.button.configure(text="Connect")
            self.session = None

    def receive(self, _sender, data):
        if len(data) != 20:
            return
        now = time.monotonic()
        prev = self.state.get("cycles")
        decode(data, self.state)
        self.last_frame = now
        s = self.state
        if data[0] == 0xA7:
            if s["cycles"] and s["cycles"] != prev:
                self.last_cycle = now
            self.rows["MCU uptime"].set(f"{s['uptime_ms'] / 1000:.2f} s")
            self.rows["Simulated current"].set(f"{s['simulated_ma']} mA")
            self.rows["AFE cycles"].set(str(s["cycles"]))
            self.rows["Peak SWI"].set(f"{s['peak_us']} µs")
            self.rows["Notification failures"].set(str(s["notify_failures"]))
        elif data[0] == 0xAA:
            self.rows["Thermistors"].set(s["thermistors"])
        elif data[0] == 0xA9:
            status = {0: "hourly checkpoint", 1: "record unreadable; counting this boot",
                      2: "checkpoint write failed"}.get(s.get("usage_status"), "storage status unknown")
            self.rows["Usage counter"].set(f"{s['usage_seconds'] / 3600:.2f} h ({status})")
            self.rows["Board inputs"].set(f"ALERT edges {s['alert_edges']} · SW1 held {s['button_seconds']} s")
            self.rows["SOC"].set(f"{s['soc']}%" if s["model_ready"] else "Awaiting valid samples")
            self.rows["Battery chart state"].set(str(s["battery_state"]))
        elif data[0] == 0xA8:
            self.rows["Heap"].set(f"{s['heap_free']} B free · minimum {s['heap_min']} B")
            self.rows["BLE app stack"].set(f"{s['stack_min']} B minimum free")
            self.rows["Last disconnect"].set(
                f"0x{s['disconnect_reason']:02X} · {s['drops']} since boot" if s["drops"] else "None since boot")
            self.rows["Reset register"].set(f"0x{s['reset_register']:08X}")
        elif data[0] == 0xA3 and s.get("cells_complete") and s.get("seq") == data[1]:
            self.rows["Cells (mV)"].set("  ".join(str(v) for v in s["cells"]))
            self.rows["Pack"].set(f"{s['stack_mv'] / 1000:.2f} V")
            self.rows["Temperature"].set(f"{s['die_c']:.1f} °C (AFE die)")

    def refresh(self):
        if not self.connected or self.last_frame is None:
            return
        now = time.monotonic()
        age = now - self.last_frame
        self.rows["Connection"].set(f"Connected · last frame {age:.1f} s ago")
        if age >= 5:
            label = "Unknown · telemetry interrupted"
        elif self.last_cycle is None:
            label = "Awaiting completed cycle"
        else:
            elapsed = now - self.last_cycle
            label = (f"No cycle advance observed for {elapsed:.1f} s" if elapsed >= 5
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
