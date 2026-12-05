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
from bms_dashboard.live import LivePanel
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
        assert panel.pack_values.get("Stack voltage") == "—"
        panel.receive(b)
        panel.receive(status)
        assert panel.cell_values[13].cget("text") == "3.714 V"
        assert panel.pack_values.get("Stack voltage") == "52.19 V"
        assert panel.pack_values.get("AFE sleep") == "Sleeping · autonomous sleep allowed"
        assert panel.temperature.get("AFE die") == "24.7 °C"
        panel.receive(struct.pack("<BBIIIHI", 0xA7, 0, 1000, 150, 90, 221, 0))
        assert panel.pack_values.get("AFE cycles") == "150"
        assert panel.pack_values.get("CC2 current") == "+2.21 A"  # 0xA7 [14..15]: 221 x 10 mA, every set
        panel.receive(struct.pack("<BBIIIhI", 0xA7, 0, 1000, 151, 90, -10000, 0))
        assert panel.pack_values.get("CC2 current") == "-100.00 A"
        panel.receive(struct.pack("<BBIIIhI", 0xA7, 0, 1000, 152, 90, -32768, 0))  # 0x8000: not measured
        assert panel.pack_values.get("CC2 current") == "-100.00 A"  # last value kept
        panel.receive(struct.pack("<BBIhBB10x", 0xB3, 0, 126, -221, 2, 1))
        assert panel.pack_values.get("CC2 current") == "-221 mA"
        panel.receive(struct.pack("<BBIhBB10x", 0xB3, 0, 126, -9500, 3, 1))  # -95 A discharging, 10 mA units
        assert panel.pack_values.get("CC2 current") == "-95.00 A"
        assert panel.pack_values.get("Partial cycles") == "—"
        assert panel.pack_values.get("DIO23") == "High · charging allowed"
        assert panel.board.get("MCU uptime") == "1 s"
        ms, received = panel.uptime_anchor
        panel.uptime_anchor = ms, received - 1.1
        panel.refresh()
        assert panel.board.get("MCU uptime") == "2 s"
        panel.uptime_anchor = ms, received - 20
        panel.refresh()
        assert panel.board.get("MCU uptime") == "7 s · stale"
        assert panel.board.get("Peak SWI") == "90 µs"
        assert panel.board.get("Notification failures") == "0"
        inputs = struct.pack("<BBfffHHBB", 0xB0, 255, 3.71, 3.72, -0.0006, 37112, 10, 0xC3, 2)
        panel.receive(inputs)
        assert panel.pack_values.get("SOC model input") == "3.72000 V"
        assert panel.board.get("Model step interval") == "100 ms"
        assert panel.board.get("Last charge exit") == "Falling voltage"
        output = io.StringIO()
        capture = CsvCapture(output)
        capture.write("board", "notification", capture.snapshot(panel, []), frame=p.decode(inputs))
        row = next(csv.DictReader(io.StringIO(output.getvalue())))
        assert abs(float(row["mean_cell_v"]) - 3.71) < 1e-6 and int(row["model_interval_ms"]) == 100
        assert row["cell_14_mv"] == "3714" and row["input_seq"] == row["cell_set_seq"] == "255"
        assert row["raw_hex"] == inputs.hex() and row["uptime_ms"] == "1000"
        cycles = struct.pack("<BBffIIBB", 0xB1, 7, 3.0, 12.5, 98765, 4321, 1, 1)
        panel.receive(struct.pack("<BBffIIBB", 0xB1, 6, 2, 0.25, 100, 100, 1, 1))
        assert panel.pack_values.get("Partial cycles") == "0.005"
        panel.receive(struct.pack("<BBffIIBB", 0xB1, 6, 3, 50, 200, 200, 2, 1))
        assert panel.pack_values.get("Partial cycles") == "0.000"
        panel.receive(cycles)
        assert panel.pack_values.get("Partial cycles") == "0.250"
        assert panel.pack_values.get("MATLAB cycle count") == "3 · capacity sum 12.5 / 50"
        assert panel.pack_values.get("Model steps") == "98765"
        capture.write("board", "notification", capture.snapshot(panel, []), frame=p.decode(cycles))
        row = list(csv.DictReader(io.StringIO(output.getvalue())))[-1]
        assert row["matlab_cycle_count"] == "3.0" and row["model_steps"] == "98765"
        assert row["matlab_capacity_sum"] == "12.5" and row["matlab_cycle_state"] == "1"
        panel.receive(bytes([0xB0, 0]) + bytes(18))
        assert panel.pack_values.get("SOC model input") == "No model step"
        assert capture.snapshot(panel, [])["soc_input_v"] is None
        # 0xAF, firmware layout: max, min (int16 mV), delta (uint16 mV), sum (uint32 mV), cycle, flags.
        stats = struct.pack("<BBhhHIIB3x", 0xAF, 0, 3745, 3730, 15, 52349, 140, 0x03)
        assert len(stats) == 20
        panel.receive(stats)
        assert panel.pack_values.get("Cell delta (AFE)") == "15 mV · max 3.745 V · min 3.730 V"
        assert panel.pack_values.get("Cell sum (AFE)") == "52.35 V"
        panel.receive(struct.pack("<BBhhHIIB3x", 0xAF, 0, 3745, 0, 3745, 52349, 141, 0x01))
        assert "not verified" in panel.pack_values.get("Cell delta (AFE)")
        panel.receive(bytes([0xAF, 0]) + bytes(18))
        assert panel.pack_values.get("Cell delta (AFE)") == "Awaiting first AFE sample"
        panel.receive(struct.pack("<6BI10x", 0xA9, 0, 60, 2, 11, 1, 150))
        assert panel.pack_values.get("Battery chart") == "Sleep (11)"
        panel.receive(struct.pack("<6BIIHI", 0xA9, 0, 60, 2, 11, 1, 150, 9, 4, 7200))
        assert panel.board.get("Estimator") == "2"
        assert panel.board.get("Inputs") == "ALERT edges 9 · SW1 held 4 s"
        assert panel.board.get("Usage") == "2.00 h"
        panel.receive(struct.pack("<BBIIHHBBI", 0xA8, 0, 5000, 1500, 880, 1, 8, 2, 0x1234))
        assert panel.board.get("Heap") == "5000 B free · minimum 1500 B"
        assert panel.board.get("BLE app stack") == "880 B minimum free"
        assert panel.board.get("Usage") == "2.00 h (checkpoint write failed)"
        panel.receive(bytes([0xA3, 255, 0x08, 0x40, 0x02]) + bytes(15))
        assert panel.board.get("Safety status") == "A 0x08 · B 0x40 · C 0x02"
        assert panel.cell_values[13].cget("text") == "3.714 V"
        panel.receive(struct.pack("<4BQ8x", 0xA6, 0, 0x14, 0, 0))
        assert panel.board.get("Board clock") == "not synchronized"
        panel.receive(struct.pack("<4BQ8x", 0xA6, 0, 0x14, 0, 0x100000001))
        assert "2106" in panel.board.get("Board clock")
        panel.receive(struct.pack("<BB6hBBI", 0xAA, 0, -450, 0, 247, 0, 0, 0, 5, 0, 150))
        assert "TS3 24.7" in panel.temperature.get("Thermistors")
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
        assert panel.cell_values[13].cget("text") == "—"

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
        assert panel.pack_values.get("Stack voltage") == "—"
    finally:
        root.destroy()


if __name__ == "__main__":
    main()
    print("Live dashboard telemetry tests passed")
