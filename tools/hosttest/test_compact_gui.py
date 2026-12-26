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
    health = struct.pack("<BBII4xhI", 0xA7, 2, 300000, 120, 672, 9)
    monitor.receive(None, health)
    assert health.hex() in capture.getvalue()
    assert monitor.rows["Current (CC3)"].get() == "+6.72 A"  # 0xA7 [14..15]: 672 x 10 mA
    monitor.receive(None, struct.pack("<BBIhBB10x", 0xB3, 0, 25, 672, 1, 0))
    assert monitor.rows["Current (CC3)"].get() == "+67.2 mA"
    monitor.receive(None, struct.pack("<BBIhBB10x", 0xB3, 0, 25, 10000, 3, 0))  # 10000 x 10 mA
    assert monitor.rows["Current (CC3)"].get() == "+100.00 A"
    monitor.receive(None, struct.pack("<BBIhBB10x", 0xB3, 0, 25, 0, 0, 0))  # CC3 not read yet: kept
    assert monitor.rows["Current (CC3)"].get() == "+100.00 A"
    monitor.receive(None, struct.pack("<BBhiBHB8x", 0xB4, 0, 0, 0, 3, 110, 0xFF))
    assert monitor.rows["CC3 raw"].get() == "not read yet"
    monitor.receive(None, struct.pack("<BBhiBHB8x", 0xB4, 1, -2801, -104900, 3, 110, 0))
    assert monitor.rows["Current (CC3)"].get() == "-28.01 A"
    assert monitor.rows["CC3 raw"].get().startswith("-104900 counts = -3101.3 µV")
    monitor.receive(None, struct.pack("<BBff4xIBB", 0xB1, 3, 1, 12.5, 100, 1, 1))
    assert monitor.rows["Partial cycles"].get() == "sum 12.50"  # no configuration read: no capacity
    assert monitor.rows["Cycles"].get() == "1"
    monitor.last_cycle = time.monotonic() - 9
    monitor.receive(None, health)
    monitor.refresh()
    assert "No cycle advance" in monitor.rows["AFE sampling"].get()
    monitor.last_frame = time.monotonic() - 9
    monitor.refresh()
    assert "telemetry interrupted" in monitor.rows["AFE sampling"].get()
    memory = struct.pack("<BB10xHBBI", 0xA8, 2, 1, 8, 0, 0x1234)
    monitor.receive(None, memory)
    assert "0x08" in monitor.rows["Last disconnect"].get()
    ntc = struct.pack("<BB6hBBI", 0xAA, 2, -450, 11, 247, 1400, -120, 180, 0x3d, 0x52, 120)
    monitor.receive(None, ntc)
    assert "Active: I2C recovery" in monitor.rows["Peripheral faults"].get()
    assert "since boot: AFE retry, BLE notify error" in monitor.rows["Peripheral faults"].get()
    monitor.receive(None, struct.pack("<4BQ8x", 0xA6, 0, 0x13, 0, 0x100000001))
    assert "2106" in monitor.rows["Board UTC"].get()
    assert "NTC2 disabled" in monitor.rows["Thermistors"].get()
    assert "NTC3 24.7" in monitor.rows["Thermistors"].get()
    assert "NTC1 open" in monitor.rows["Thermistors"].get()
    assert "NTC4 short" in monitor.rows["Thermistors"].get()
    model = struct.pack("<BBBxBBI6xI", 0xA9, 2, 60, 0, 1, 120, 0)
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
        from bms_compact_cli import ALL_FIELDS, CURRENT_FIELDS, FIELDS, PACK_FIELDS, UUID_CMD, decode
        assert "OCC" in decode(struct.pack("<BBIIIBBBBH", 0xAB, 1, 0x4, 0xC, 10, 0, 0, 0x0D, 0, 0), {})
        assert "Pack OV" in decode(struct.pack("<BBIIIBBBBH", 0xAB, 1, 0x10, 0x10, 10, 0, 0, 0x0D, 0, 0), {})
        values = list(range(12)) + [0] * 12
        send_pack = [False]
        sent = []
        class Board:
            async def write_gatt_char(self, uuid, payload, response):
                assert uuid == UUID_CMD and response
                sent.append(payload[0])
                if payload[0] == 0x11:
                    values[payload[1]] = int.from_bytes(payload[2:], "little")
                ack_extra = bytes((3,)) + bytes(15) if (payload[0] == 0x10 and send_pack[0]) else bytes(16)
                monitor.receive(None, bytes((0xA6, 3, payload[0], 0)) + ack_extra)
                if payload[0] == 0x10:
                    monitor.receive(None, struct.pack("<BB9H", 0xA4, 3, *values[:9]))
                    monitor.receive(None, struct.pack("<BB9H", 0xA5, 3, *values[9:18]))
                    if send_pack[0]:
                        monitor.receive(None, struct.pack("<BB7H4B", 0xB5, 3, *values[18:25], *values[25:29]))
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
        # Current-sense firmware populates fields 12..17 cleanly.
        values[12:18] = [3500, 33, 11000, 50, 16500, 7]
        await monitor.settings_command(False)
        assert len(monitor.state["thr"]) == len(FIELDS) + len(CURRENT_FIELDS) and monitor.state["thr"]["ocd2DelayMs"] == 7
        # Protocol 10+ 0xB5 frame populates Pack OV/UV fields 18..23 cleanly.
        send_pack[0] = True
        values[18:24] = [5950, 5894, 3920, 4200, 6700, 6700]
        values[24:29] = [2500, 0, 0, 0, 0]  # firmware 0.6.56 has no temperature times
        await monitor.settings_command(False)
        assert len(monitor.state["thr"]) == len(ALL_FIELDS) - 4
        values[25:29] = [3, 40, 25, 7]
        await monitor.settings_command(False)
        assert len(monitor.state["thr"]) == len(ALL_FIELDS) and len(PACK_FIELDS) == 7
        assert monitor.state["thr"]["shutdownMv"] == 2500 and ALL_FIELDS.index("otDetectS") == 25
        assert [monitor.state["thr"][n] for n in ALL_FIELDS[25:]] == [3, 40, 25, 7]
        assert monitor.state["thr"]["packOvTrip10mV"] == 5950 and monitor.state["thr"]["packUvDelayMs"] == 6700
    asyncio.run(check_settings())
finally:
    root.destroy()
print("Compact GUI and packet checks passed")
