"""Exercise compact telemetry with deterministic frames and a hidden Tk window."""
import asyncio
import csv
import io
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
    capture = io.StringIO()
    monitor.log_file, monitor.log_writer = capture, csv.writer(capture)
    health = struct.pack("<BBIIIHI", 0xA7, 2, 300000, 120, 83, 672, 9)
    monitor.receive(None, health)
    assert health.hex() in capture.getvalue()
    assert monitor.rows["CC2 current"].get() == "+6.72 A"  # 0xA7 [14..15]: 672 x 10 mA
    monitor.receive(None, struct.pack("<BBIhBB10x", 0xB3, 0, 25, 672, 1, 0))
    assert monitor.rows["CC2 current"].get() == "+67.2 mA"
    monitor.receive(None, struct.pack("<BBIhBB10x", 0xB3, 0, 25, 10000, 3, 0))  # 10000 x 10 mA
    assert monitor.rows["CC2 current"].get() == "+100.00 A"
    monitor.receive(None, struct.pack("<BBffIIBB", 0xB1, 3, 1, 12.5, 100, 100, 1, 1))
    assert monitor.rows["Partial cycles"].get() == "0.250"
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
    ntc = struct.pack("<BB6hBBI", 0xAA, 2, -450, 11, 247, 1400, -120, 180, 0x3d, 0x52, 120)
    monitor.receive(None, ntc)
    assert "Active: I2C recovery" in monitor.rows["Peripheral faults"].get()
    assert "since boot: AFE retry, BLE notify error" in monitor.rows["Peripheral faults"].get()
    monitor.receive(None, struct.pack("<4BQ8x", 0xA6, 0, 0x13, 0, 0x100000001))
    assert "2106" in monitor.rows["Board UTC"].get()
    assert "TS2 disabled" in monitor.rows["Thermistors"].get()
    assert "TS3 24.7" in monitor.rows["Thermistors"].get()
    assert "TS1 open" in monitor.rows["Thermistors"].get()
    assert "CFETOFF short" in monitor.rows["Thermistors"].get()
    model = struct.pack("<6BI10x", 0xA9, 2, 60, 1, 0, 1, 120)
    monitor.receive(None, model)
    assert monitor.rows["SOC"].get() == "60%"
    assert monitor.rows["Battery chart state"].get() == "Standby (0)"
    state = {}
    assert decode(health[:-1], state) is None
    decode(bytes([0xA1, 1]) + bytes(18), state)
    decode(bytes([0xA2, 2]) + bytes(18), state)
    assert "incomplete" in decode(bytes([0xA3, 1]) + bytes(18), state)
    monitor.receive(None, bytes([0xA1, 7]) + bytes(18))
    for batt, label in ((0x8004, "Sleeping · autonomous sleep allowed"), (0, "Awake · autonomous sleep disabled")):
        monitor.receive(None, bytes([0xA2, 7]) + bytes(14) + struct.pack("<HH", batt, 0))
        monitor.receive(None, bytes([0xA3, 7]) + bytes(18))
        assert monitor.rows["AFE sleep status"].get() == label
    async def check_settings():
        from bms_compact_cli import FIELDS, UUID_CMD
        values = list(range(12))
        sent = []
        class Board:
            async def write_gatt_char(self, uuid, payload, response):
                assert uuid == UUID_CMD and response
                sent.append(payload[0])
                if payload[0] == 0x11:
                    values[payload[1]] = int.from_bytes(payload[2:], "little")
                monitor.receive(None, bytes((0xA6, 3, payload[0], 0)) + bytes(16))
                if payload[0] == 0x10:
                    monitor.receive(None, struct.pack("<BB9H", 0xA4, 3, *values[:9]))
                    monitor.receive(None, struct.pack("<BB3H12x", 0xA5, 3, *values[9:]))
        monitor.client = Board()
        await monitor.settings_command(False)
        assert len(monitor.state["thr"]) == len(FIELDS)
        await monitor.settings_command(True)
        assert sent == [0x10]
        monitor.value.delete(0, tk.END)
        monitor.value.insert(0, "4250")
        await monitor.settings_command(True)
        assert sent == [0x10, 0x11, 0x10]
        assert monitor.value.get() == "4250"
    asyncio.run(check_settings())
finally:
    root.destroy()
print("Compact GUI and packet checks passed")
