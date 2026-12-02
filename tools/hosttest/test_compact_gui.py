"""Exercise compact telemetry with deterministic frames and a hidden Tk window."""
import struct
import sys
import time
import tkinter as tk
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from bms_compact_gui import Monitor
from bms_compact_cli import decode

root = tk.Tk()
root.withdraw()
try:
    monitor = Monitor(root)
    monitor.connected = True
    health = struct.pack("<BBIIIHI", 0xA7, 2, 300000, 120, 83, 672, 9)
    monitor.receive(None, health)
    assert monitor.rows["Simulated current"].get() == "672 mA"
    monitor.last_cycle = time.monotonic() - 7
    monitor.receive(None, health)
    monitor.refresh()
    assert "No cycle advance" in monitor.rows["AFE sampling"].get()
    monitor.last_frame = time.monotonic() - 8
    monitor.refresh()
    assert "telemetry interrupted" in monitor.rows["AFE sampling"].get()
    memory = struct.pack("<BBIIHHBxI", 0xA8, 2, 5000, 1500, 880, 1, 8, 0x1234)
    monitor.receive(None, memory)
    assert "1500 B" in monitor.rows["Heap"].get()
    assert "880 B" in monitor.rows["BLE app stack"].get()
    assert "0x08" in monitor.rows["Last disconnect"].get()
    ntc = struct.pack("<BB6hBBI", 0xAA, 2, -450, 11, 247, 1400, -120, 180, 0x3d, 0, 120)
    monitor.receive(None, ntc)
    assert "TS2 disabled" in monitor.rows["Thermistors"].get()
    assert "TS3 24.7" in monitor.rows["Thermistors"].get()
    assert "TS1 open" in monitor.rows["Thermistors"].get()
    assert "CFETOFF short" in monitor.rows["Thermistors"].get()
    model = struct.pack("<6BI10x", 0xA9, 2, 60, 1, 0, 1, 120)
    monitor.receive(None, model)
    assert monitor.rows["SOC"].get() == "60%"
    state = {}
    assert decode(health[:-1], state) is None
    decode(bytes([0xA1, 1]) + bytes(18), state)
    decode(bytes([0xA2, 2]) + bytes(18), state)
    assert "incomplete" in decode(bytes([0xA3, 1]) + bytes(18), state)
finally:
    root.destroy()
print("Compact GUI and packet checks passed")
