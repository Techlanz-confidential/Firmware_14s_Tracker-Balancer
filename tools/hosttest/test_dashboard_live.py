"""Exercise live telemetry with fragmented cell sets and independent MCU heartbeats."""
from concurrent.futures import Future
import csv
import io
from pathlib import Path
import struct
import sys
import tkinter as tk

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from bms_dashboard import protocol as p
from bms_dashboard.live import CELLS, LivePanel
from bms_dashboard.csv_capture import CsvCapture


def main():
    root = tk.Tk()
    root.withdraw()
    try:
        panel = LivePanel(root)
        a = struct.pack("<BB9H", 0xA1, 255, *range(3701, 3709), 5219)
        b = struct.pack("<BB6HhHH", 0xA2, 255, *range(3709, 3715), 247, 0x8004, 0)
        status = bytes([0xA3, 255]) + bytes(18)
        panel.receive(a)
        panel.receive(bytes([0xA2, 0]) + b[2:])
        panel.receive(status)
        assert panel.pack_values.get("Pack voltage") == "—"
        panel.receive(b)
        panel.receive(status)
        assert panel.cell_values[11].cget("text") == "3.712 V"
        assert panel.pack_values.get("Pack voltage") == "52.19 V"
        assert panel.pack_values.get("AFE sleep") == "Sleeping · autonomous sleep allowed"
        assert panel.temperature.get("AFE die") == "24.7 °C"
        # One tile per cell of the board; on 12S the two empty wire slots count for nothing.
        n = CELLS
        assert len(panel.cell_tiles) == n and panel.tiles["spread"].value.cget("text") == f"{n - 1} mV"
        assert panel.tiles["spread"].sub.cget("text") == f"High {n} · low 1"
        assert panel.tiles["pack"].value.cget("text") == "52.19 V"
        assert [tile.tag.cget("text") for tile in panel.cell_tiles] == ["LOW"] + [""] * (n - 2) + ["HIGH"]
        # Bleeding: requested first, then what the AFE itself reports (byte 3 = 0xB1).
        def model(flag, asked, confirmed):
            panel.receive(struct.pack("<BBBBBBIHHHI", 0xA9, 0, 60, flag, 0, 1, 1, asked, 3800, confirmed, 0))
            return [i + 1 for i, tile in enumerate(panel.cell_tiles) if tile.tag.cget("text") == "BLEED"]
        assert model(0xB0, 0x8001, 0) == [1, n] and "not confirmed" in panel.cell_caption.cget("text")
        assert model(0xB1, 0x8001, 0x4001) == [1, n - 1] and "bleeding confirmed" in panel.cell_caption.cget("text")
        assert model(0xB1, 0x8001, 0) == [] and "reports none" in panel.cell_caption.cget("text")
        assert model(0x00, 0, 0) == [] and "bleeding" not in panel.cell_caption.cget("text")
        assert panel.tiles["soc"].value.cget("text") == "60%" and panel.tiles["state"].value.cget("text") == "Standby"
        for name in panel.trend.points:
            panel.trend.select(name)
        assert [round(v, 2) for _, v in panel.trend.points["Pack voltage"]] == [52.19]
        panel.receive(struct.pack("<BBII4xhI", 0xA7, 0, 1000, 150, 221, 0))
        assert panel.pack_values.get("AFE cycles") == "150"
        assert panel.pack_values.get("Current (CC3)") == "+2.21 A"  # 0xA7 [14..15]: 221 x 10 mA, every set
        panel.receive(struct.pack("<BBII4xhI", 0xA7, 0, 1000, 151, -10000, 0))
        assert panel.pack_values.get("Current (CC3)") == "-100.00 A"
        panel.receive(struct.pack("<BBII4xhI", 0xA7, 0, 1000, 152, -32768, 0))  # 0x8000: not measured
        assert panel.pack_values.get("Current (CC3)") == "-100.00 A"  # last value kept
        panel.receive(struct.pack("<BBIhBB10x", 0xB3, 0, 126, -221, 2, 1))
        assert panel.pack_values.get("Current (CC3)") == "-221 mA"
        panel.receive(struct.pack("<BBIhBB10x", 0xB3, 0, 126, -9500, 3, 1))  # -95 A discharging, 10 mA units
        assert panel.pack_values.get("Current (CC3)") == "-95.00 A"
        # 0xB4: CC3 (DASTATUS5) in 10 mA, raw counts, shunt 110 uOhm, read 1 cycle ago.
        panel.receive(struct.pack("<BBhiBHB8x", 0xB4, 0, -2801, -104900, 3, 110, 1))
        assert panel.pack_values.get("Current (CC3)") == "-28.01 A"
        assert panel.pack_values.get("CC3 raw") == "-104900 counts = -3101.3 µV = -28.19 A at 110 µΩ"
        assert panel.pack_values.get("Partial cycle") == "—"
        assert panel.pack_values.get("DIO23") == "High · charging allowed"
        assert panel.board.get("MCU uptime") == "1 s"
        ms, received = panel.uptime_anchor
        panel.uptime_anchor = ms, received - 1.1
        panel.refresh()
        assert panel.board.get("MCU uptime") == "2 s"
        panel.uptime_anchor = ms, received - 20
        panel.refresh()
        assert panel.board.get("MCU uptime") == "9 s · stale"
        assert panel.board.get("Notification failures") == "0"
        output = io.StringIO()
        capture = CsvCapture(output)
        cycles = struct.pack("<BBff4xIBB", 0xB1, 255, 3.0, 12.5, 4321, 1, 1)
        panel.receive(struct.pack("<BBff4xIBB", 0xB1, 6, 2, 0.25, 100, 1, 1))
        assert panel.pack_values.get("Partial cycle") == "sum 0.25"  # configuration not read yet
        panel.set_pack(22000, 1)  # voltage mode: a cycle at 50, whatever the capacity
        panel.receive(struct.pack("<BBff4xIBB", 0xB1, 6, 3, 50, 200, 2, 1))
        assert panel.pack_values.get("Partial cycle") == "0.000 · 0.00 of 44 Ah"
        panel.receive(cycles)
        assert panel.pack_values.get("Partial cycle") == "0.250 · 11.00 of 44 Ah"
        panel.set_pack(30000, 2)  # current mode: the sum is the charge in and out, Ah
        panel.receive(cycles)
        assert panel.pack_values.get("Partial cycle") == "0.208 · 12.50 of 60 Ah"
        assert panel.pack_values.get("Cycles") == "3"
        capture.write("board", "notification", capture.snapshot(panel, []), frame=p.decode(cycles))
        row = list(csv.DictReader(io.StringIO(output.getvalue())))[-1]
        assert row["cell_12_mv"] == "3712" and f"cell_{n + 1}_mv" not in row and row["cell_set_seq"] == "255"
        assert row["raw_hex"] == cycles.hex() and row["uptime_ms"] == "1000"
        assert row["matlab_cycle_count"] == "3.0"
        assert row["matlab_capacity_sum"] == "12.5" and row["matlab_cycle_state"] == "1"
        # Cells and every current come first, right after time and frame type.
        header = next(csv.reader(io.StringIO(output.getvalue())))
        assert header[5:8 + n] == ["pack_mv", *(f"cell_{i}_mv" for i in range(1, n + 1)), "cc3_ma", "cc3_counts"]
        assert not any(name.startswith(("cc1", "cc2")) for name in header)
        currents = struct.pack("<BBhiBHB8x", 0xB4, 7, -2801, -104900, 3, 110, 1)
        panel.receive(currents)
        capture.write("board", "notification", capture.snapshot(panel, []), frame=p.decode(currents))
        row = list(csv.DictReader(io.StringIO(output.getvalue())))[-1]
        assert row["frame_type"] == "0xB4" and row["cell_1_mv"] == "3701" and row["pack_mv"] == "52190"
        assert row["cc3_ma"] == "-28010"
        assert (row["cc3_counts"], row["shunt_uohm"]) == ("-104900", "110")
        assert round(float(row["cc3_shunt_uv"]), 1) == -3101.3
        assert round(float(row["cc3_counts_ma"])) == -28193 and row["currents_age"] == "1"
        # 0xAF, firmware layout: max, min (int16 mV), delta (uint16 mV), sum (uint32 mV), cycle, flags.
        stats = struct.pack("<BBhhHIIB3x", 0xAF, 0, 3745, 3730, 15, 52349, 140, 0x03)
        assert len(stats) == 20
        panel.receive(stats)
        assert panel.pack_values.get("Cell delta (AFE)") == "15 mV · max 3.745 V · min 3.730 V"
        assert panel.pack_values.get("Stack voltage") == "52.35 V"
        panel.receive(struct.pack("<BBhhHIIB3x", 0xAF, 0, 3745, 0, 3745, 52349, 141, 0x01))
        assert "not verified" in panel.pack_values.get("Cell delta (AFE)")
        panel.receive(bytes([0xAF, 0]) + bytes(18))
        assert panel.pack_values.get("Cell delta (AFE)") == "Awaiting first AFE sample"
        panel.receive(struct.pack("<BBBxBBI6xI", 0xA9, 0, 60, 11, 1, 150, 7200))
        assert panel.pack_values.get("Battery chart") == "Sleep (11)"
        assert panel.board.get("Usage") == "2.00 h"
        panel.receive(struct.pack("<BB10xHBBI", 0xA8, 0, 1, 8, 2, 0x1234))
        assert panel.board.get("Usage") == "2.00 h (checkpoint write failed)"
        panel.receive(bytes([0xA3, 255, 0x08, 0x40, 0x02]) + bytes(15))
        assert panel.board.get("Safety status") == "A 0x08 · B 0x40 · C 0x02"
        assert panel.cell_values[11].cget("text") == "3.712 V"
        panel.receive(struct.pack("<4BQ8x", 0xA6, 0, 0x14, 0, 0))
        assert panel.board.get("Board clock") == "not synchronized"
        panel.receive(struct.pack("<4BQ8x", 0xA6, 0, 0x14, 0, 0x100000001))
        assert "2106" in panel.board.get("Board clock")
        panel.receive(struct.pack("<BB6hBBI", 0xAA, 0, -450, 0, 247, 0, 0, 0, 5, 0, 150))
        assert "NTC3 24.7" in panel.temperature.get("Thermistors")
        unavailable = struct.pack("<BB6hBBI", 0xAA, 0, *([250] * 6), 0, 0, 150)
        # A completed A1/A2/A3 set carries the actual configuration flags and error.
        for flags, error in ((1, 8), (0, 9), (3, 0)):
            panel.receive(a)
            panel.receive(b)
            status = bytearray([0xA3, 255]) + bytearray(18)
            status[5:8] = bytes((4, error, flags))
            panel.receive(bytes(status))
            panel.receive(unavailable)
            assert "No measured NTCs" in panel.temperature.get("Thermistors")
        for count in range(7):
            panel.receive(struct.pack("<BB6hBBI", 0xAA, 0, 201, 202, 203, 204, 205, 206, (1 << count) - 1, 0, 151))
            text = panel.temperature.get("Thermistors")
            if count == 0:
                assert "No measured NTCs" in text
                continue
            for i, pin in enumerate(("NTC1", "NTC2", "NTC3", "NTC4", "NTC5", "NTC6")):
                assert f"{pin} " + (f"20.{i+1} °C" if i < count else "disabled") in text
            assert "TS2" not in text
        assert str(panel.read_clock_button.cget("state")) == "disabled"

        class Link:
            def __init__(self):
                self.sent = []

            def send(self, payload):
                self.sent.append(bytes(payload))
                extra = struct.pack("<Q", 1_700_000_000) + bytes(8)
                future = Future()
                future.set_result(p.Ack(payload[0], 0, extra))
                return future

        link = Link()
        wired = LivePanel(root, link, lambda future, handler: handler(future))
        wired.set_connected(True)
        wired.request_clock(False)
        assert link.sent[-1] == bytes((0x14, 0, 0, 0))
        assert wired.board.get("Board clock").startswith("2023-11-14")
        before = len(link.sent)
        wired.set_connected(False)
        wired.request_clock(True)
        assert len(link.sent) == before
        wired.set_connected(True)
        wired.request_clock(True)
        assert link.sent[-1][0] == 0x13 and len(link.sent[-1]) == 9
        failed = Future()
        failed.set_result(p.Ack(0x14, 3, bytes(16)))
        wired._clock_done(failed)
        assert wired.board.get("Board clock") == "out of range"
        panel.reset()
        panel.receive(b)
        panel.receive(status)
        assert panel.cell_values[11].cget("text") == "—"

        # An open wire (0 mV) is shown in red, a good cell in the normal colour.
        colors = panel.colors
        zero = struct.pack("<BB9H", 0xA1, 7, 0, *range(3702, 3709), 5219)
        panel.receive(zero)
        panel.receive(bytes([0xA2, 7]) + b[2:])
        panel.receive(bytes([0xA3, 7]) + bytes(18))
        assert panel.cell_values[0].cget("text") == "0.000 V"
        assert panel.cell_values[0].cget("fg") == colors["bad"]
        assert panel.cell_values[1].cget("fg") == colors["text"]

        # Still connected but no complete set for longer than CELL_SET_STALE_S: flagged and dimmed.
        import bms_dashboard.live as live_module
        panel.refresh()
        assert not panel.sample_age.get().startswith("STALE")
        panel.last_set -= live_module.CELL_SET_STALE_S + 1
        panel.refresh()
        assert panel.sample_age.get().startswith("STALE: Last complete set #7")
        assert panel.cell_values[1].cget("fg") == colors["muted"]
        assert panel.sample_age_label.cget("fg") == colors["warn"]
        # The next complete set clears it.
        panel.receive(zero)
        panel.receive(bytes([0xA2, 7]) + b[2:])
        panel.receive(bytes([0xA3, 7]) + bytes(18))
        panel.refresh()
        assert not panel.sample_age.get().startswith("STALE")
        assert panel.cell_values[1].cget("fg") == colors["text"]
        assert panel.cell_values[0].cget("fg") == colors["bad"]
        # A disconnect (reset) leaves no old values behind.
        panel.reset()
        assert all(v.cget("text") == "—" for v in panel.cell_values)
        assert panel.pack_values.get("Pack voltage") == "—"
    finally:
        root.destroy()


if __name__ == "__main__":
    main()
    print("Live dashboard telemetry tests passed")
