"""Exercise SW1 confirm bar, SOC testing page, 5+5 point current calibration,
0xA8 heap/memory stats, and conditional BMS_SW1_TEST_CMD_ENABLED hiding."""
import queue
import struct
import sys
import tkinter as tk
from concurrent.futures import Future
from pathlib import Path

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parents[1] / "tools"))

from bms_dashboard import features  # noqa: E402
from bms_dashboard import protocol as p  # noqa: E402
from bms_dashboard.app import Dashboard  # noqa: E402
from bms_dashboard.calibration_panel import CalibrationPoint, compute_multi_point_calibration  # noqa: E402


class TestLink:
    def __init__(self):
        self.events = queue.Queue()
        self.sent = []
        self.cal_calls = []
        self.records = {}
        self.seq = 10
        self.pack_calls = []
        self.point_calls = []
        self.table_points = 0
        self.stored = 10

    @staticmethod
    def done(val):
        f = Future()
        f.set_result(val)
        return f

    def start_scan(self):
        return self.done(None)

    def connect(self, addr):
        self.events.put(("link", f"Connected to {addr}", True))
        return self.done(None)

    def disconnect(self):
        return self.done(None)

    def send(self, payload):
        self.sent.append(bytes(payload))
        cmd = payload[0]
        if cmd == 0x17:
            extra = bytes((0, 6, 32, 9)) + struct.pack("<HHBBHHBB", 0x7695, 0xCFFF, 3, 0x0D, 0x1111, 0x1111, 1, 4)
            return self.done(p.Ack(0x17, 0, extra))
        if cmd == 0x16:
            extra = struct.pack("<IBBHHBBI", self.seq, self.stored, p.LOG_DEPTH, 0, 0, 2, 0, 0)
            return self.done(p.Ack(0x16, 0, extra))
        return self.done(p.Ack(cmd, 0, bytes(16)))

    def apply_calibration(self, shunt_x10, meter_ma=0, bms_ma=0):
        self.cal_calls.append((shunt_x10, meter_ma, bms_ma))
        return self.done(p.Ack(p.CMD_CFG_COMMIT, 0, bytes(16)))

    def calibrate_points(self, points):
        self.point_calls.append(list(points))
        return self.done(p.CurrentCal(1, 0, 10, 0xFF, 1100, 917))

    def current_cal_info(self):
        return self.done(p.CurrentCal(0, self.table_points, 10, 0xFF, 1100, 1100))

    def calibrate_pack(self, meter_mv):
        self.pack_calls.append(meter_mv)
        return self.done(p.PackCal(p.PACK_CAL_STAGED, 0, 34058 if meter_mv else 0, 33900, 9640, 49860))

    def pack_cal_info(self):
        return self.done(p.PackCal(p.PACK_CAL_IDLE, 0, 0, 33900, 0, 49860))

    def config_status(self):
        return self.done(p.ConfigStatus(2, 0, 1, 11, 1, 0x1234, 156, 10, False, True, 3))

    def read_log(self, age):
        return self.done((self.send(bytes((0x16, 0xFF, 0, 0))).result(), None))


def test_pack_calibration_protocol():
    assert p.pack_cal_start(50100) == bytes((0x22, 1, 0xB4, 0xC3)) and p.pack_cal_factory() == bytes((0x22, 2, 0, 0))
    raw = bytes((0xA6, 1, 0x22, 0, 2)) + struct.pack("<HHHHI", 0, 34058, 33900, 9640, 49860) + bytes(3)
    assert p.pack_cal_status(p.decode(raw).body) == p.PackCal(2, 0, 34058, 33900, 9640, 49860)
    for bad in (0, 65536):
        try:
            p.pack_cal_start(bad)
        except ValueError:
            continue
        raise AssertionError("Expected ValueError for an out-of-range pack voltage")


def test_storage_protocol():
    assert p.storage_command(True) == bytes((0x1E, 3, 1, 0)) and p.storage_command(False) == bytes((0x1E, 3, 0, 0))
    assert p.storage_answer(p.Ack(0x1E, 0, struct.pack("<BH", 0, 3800) + bytes(13))) == (None, 3800)
    for reason in p.STORAGE_REFUSALS:
        assert p.storage_answer(p.Ack(0x1E, 7, struct.pack("<BH", reason, 3800) + bytes(13)))[0] == p.STORAGE_REFUSALS[reason]
    assert "no storage command" in p.storage_answer(p.Ack(0x1E, 5, bytes(16)))[0]
    last = p.CELLS
    assert p.pack_cells(p.CELL_MAP) == list(range(1, last + 1)) and p.pack_cells(0xC200) == [10, last - 1, last]
    assert p.pack_cells(0xFFFF & ~p.CELL_MAP) == []  # inputs without a cell


def test_calibration_math():
    res = compute_multi_point_calibration(110.0, [CalibrationPoint("charge", 10.0, 10.0, 12.0)])
    assert abs(res.charge_ratio - (10.0 / 12.0)) < 1e-6
    assert res.discharge_ratio is None
    assert res.new_shunt_x10 == round(1100 * 10.0 / 12.0)

    pts = [
        CalibrationPoint("charge", 10.0, 10.5, 10.0),
        CalibrationPoint("charge", 30.0, 31.5, 30.0),
        CalibrationPoint("discharge", 20.0, 21.0, 20.0),
        CalibrationPoint("discharge", 50.0, 52.5, 50.0),
    ]
    res2 = compute_multi_point_calibration(100.0, pts)
    assert abs(res2.charge_ratio - 1.05) < 1e-6
    assert abs(res2.discharge_ratio - 1.05) < 1e-6
    assert res2.new_shunt_x10 == 1050

    res3 = compute_multi_point_calibration(125.0, [])
    assert res3.new_shunt_x10 == 1250 and res3.point_count == 0

    for bad in (
        lambda: compute_multi_point_calibration(5.0, []),
        lambda: compute_multi_point_calibration(110.0, [CalibrationPoint("charge", 10.0, 10.0, 0.0)]),
        lambda: compute_multi_point_calibration(110.0, [CalibrationPoint("charge", 10.0, 10.0, 60.0)]),
    ):
        try:
            bad()
        except ValueError:
            pass
        else:
            raise AssertionError("Expected ValueError for invalid calibration input")


def test_gui_pages_enabled():
    root = tk.Tk()
    root.withdraw()
    try:
        link = TestLink()
        view = Dashboard(root, link)
        root.update_idletasks()
        assert view.sw1_bar is not None and view.sw1_bar.winfo_reqheight() >= 20
        packed = [str(w) for w in root.pack_slaves()]
        assert packed.index(str(view.sw1_bar)) < packed.index(str(view.tabs))
        titles = [view.tabs.tab(i, "text") for i in range(view.tabs.index("end"))]
        assert titles == [
            "Overview", "Details", "Faults and recovery", "Board and events",
            "Configuration", "Protection thresholds",
            "SOC Testing", "Current Calibration",
        ]
        assert view.fault_inject_page is None and view.storage_test_page is None
        assert len(view.calibration_page.rows) == 10  # 5 charge + 5 discharge

        link.events.put(("scan", "AA:BB", "VouwlBatt", -55, None))
        view.pump()
        view.toggle_connection()
        view.pump()
        view.pump()

        # Live v6 configuration includes two new fields past the warning settings.
        # Exercise the real Tk table, entry validation, BLE staging and submit button.
        cfg = view.configuration
        status = p.ConfigStatus(0, 0, 1, 0, 1, 0, 172, 11, False, False, 6)
        record = p.config_record(bytes(172))
        record["ntcEnabledMask"] = 6
        cfg.status, cfg.record = status, record
        cfg.populate()
        assert cfg.table.exists("37.0") and "count" in cfg.table.item("23.0", "text")
        assert cfg.table.exists(f"16.{p.CELLS - 1}") and not cfg.table.exists(f"16.{p.CELLS}")
        assert not cfg.table.exists("38.0")  # flight log: compiled out
        assert "Build mode" in cfg.table.item("39.0", "text")
        assert cfg.table.item("22.1", "text") == "NTC 2 offset (°C)"
        from dataclasses import replace
        cfg.table.selection_set("23.0")
        cfg.select()
        calls = []
        def capture(start, callback):
            calls.append(start())
        cfg._request = capture
        link.stage_field = lambda field, value, index: p.config_write(field, value, index)[0]
        for invalid in ("0", "7", "63", "0x3f"):
            cfg.value.set(invalid)
            cfg.stage.invoke()
            assert not calls and "1 to 6" in cfg.note.get()
        cfg.value.set("2")
        cfg.stage.invoke()
        assert calls == [bytes((0x19, 0x17, 0, 1, 2))]
        cfg.status = replace(status, state=1)
        cfg.staged_view = True
        cfg.controls()
        cfg.submit.invoke()
        assert link.sent[-1] == bytes((0x1A, 1, 0, 0))
        del cfg._request
        del link.stage_field

        # SW1 button sends 0x1E 0x01 0 0
        view.sw1_bar.button.invoke()
        view.pump()
        assert p.sw1_confirm_command() in link.sent

        # Separate SOC Test button sends 0x1E 0x02 0 0
        view.soc_test_page.test_button.invoke()
        view.pump()
        assert p.soc_test_command() in link.sent

        # 0xA8 heap stats decode cleanly alongside disconnects/reset reason
        a8 = struct.pack("<BBHHHHHHBxI", 0xA8, 1, 9000, 8200, 8000, 3, 42, 0, 0, 0x01)
        f_a8 = p.decode(a8)
        assert isinstance(f_a8.body, p.Memory)
        assert f_a8.body.heap_free == 9000 and f_a8.body.heap_min_free == 8200
        assert f_a8.body.heap_largest_block == 8000 and f_a8.body.heap_free_blocks == 3
        view.frame(f_a8)
        view.pump()
        heap_row = view.recovery.get("Heap (FreeRTOS)")
        assert "used 5,592 B (peak 6,392 B) / 14,592 B" in heap_row
        assert "free 9,000 B (min 8,200 B)" in heap_row and "largest 8,000 B" in heap_row
        import io
        from bms_dashboard.csv_capture import CsvCapture
        buf = io.StringIO()
        cap = CsvCapture(buf)
        cap.write("AA:BB", "notification", cap.snapshot(view.live, (None, view.memory, None, None, None)), frame=f_a8)
        header = buf.getvalue().splitlines()[0]
        assert "Memory_heap_free" in header and "Memory_heap_min_free" in header and "Memory_heap_largest_block" in header

        # Calibration page 5+5 entry + shunt + Apply
        page = view.calibration_page
        rows = page.rows
        rec = dict(record, shuntUohmX10=1100, buildMode=1)
        page.on_config_loaded(rec, True)       # voltage mode: nothing to sample, and it says why
        assert "Build mode" in page.status_var.get()
        assert str(page.apply_btn.cget("state")) == "disabled"
        assert str(rows[("charge", 10)]["sample_btn"].cget("state")) == "disabled"
        page.on_config_loaded(dict(rec, buildMode=2), True)
        view.pump()
        assert "Build mode" not in page.status_var.get() and str(page.apply_btn.cget("state")) == "normal"
        # The BMS column starts empty and only Sample fills it: a clamp value alone is refused.
        assert all(row["bms_var"].get() == "" for row in rows.values())
        assert str(rows[("charge", 10)]["bms_entry"].cget("state")) == "readonly"
        rows[("charge", 10)]["clamp_var"].set("12")
        page.apply_btn.invoke()
        assert not link.point_calls and "press Sample" in page.preview_var.get()

        def sample(direction, nominal, amps):
            values = iter(amps)
            page.current_ma = lambda: next(values) * 1000
            saved, page.after = page.after, lambda _ms, fn: fn()
            page.sample_row(direction, nominal)
            page.after = saved

        sample("charge", 10, [-10.0] * 8)      # wrong direction, unsteady, no current
        assert "not a charge current" in page.status_var.get() and not rows[("charge", 10)]["bms_var"].get()
        sample("charge", 10, [10, 12] * 4)
        assert "not steady" in page.status_var.get() and not rows[("charge", 10)]["bms_var"].get()
        sample("charge", 10, [0.02] * 8)
        assert "1 A or more" in page.status_var.get()
        sample("charge", 10, [10.0] * 8)
        sample("discharge", 20, [-20.0] * 8)
        page.apply_btn.invoke()
        assert not link.point_calls and "type the clamp" in page.preview_var.get()
        rows[("discharge", 20)]["clamp_var"].set("21")
        page.shunt_var.set("100")              # points and a new shunt together
        page.apply_btn.invoke()
        assert not link.point_calls and "not both" in page.preview_var.get()
        page.shunt_var.set("110.0")
        page.apply_btn.invoke()
        view.pump()
        assert link.point_calls == [[(10.0, 12.0), (-20.0, -21.0)]] and not link.cal_calls
        assert "Submitted!" in page.status_var.get()
        # A shunt value alone still goes to field 18.
        page._stop_poll()
        page.busy = False
        page.clear_points()
        page._update_controls()
        page.shunt_var.set("67.2")
        page.apply_btn.invoke()
        view.pump()
        assert link.cal_calls[-1][0] == 672
        # A saved table is shown and can be removed.
        page._stop_poll()
        page.busy = False
        assert str(page.table_btn.cget("state")) == "disabled"
        link.table_points = 7
        page.on_config_loaded(dict(rec, buildMode=2), True)
        view.pump()
        assert "7 points" in page.table_var.get()
        page.table_btn.invoke()
        view.pump()
        assert link.point_calls[-1] == []
        # Wire format, and the board's answer.
        assert p.current_cal_point(3, -20.0, -21.05) == bytes((0x23, 1, 3, 0)) + struct.pack("<hh", -2000, -2105)
        assert p.current_cal_fit(4) == bytes((0x23, 2, 4, 0)) and p.current_cal_clear() == bytes((0x23, 3, 0, 0))
        cal = p.current_cal_status(p.Ack(0x23, 0, struct.pack("<4BHH", 1, 7, 10, 0xFF, 1100, 900) + bytes(8)))
        assert (cal.state, cal.count, cal.shunt_x10, cal.staged_shunt_x10) == (1, 7, 1100, 900)

        # One storage button: starts, shows target and bleeding pack cells, then stops
        assert view.storage_button.cget("text") == "Start storage mode"
        view.storage_button.invoke()
        view.pump()
        assert link.sent[-1] == bytes((0x1E, 3, 1, 0))
        a9 = struct.pack("<BBBxBBIHHxxI", 0xA9, 1, 90, 12, 1, 100, 0x8155, 3800, 7200)
        link.events.put(("frame", p.decode(a9)))
        view.pump()
        assert view.storage_button.cget("text") == "Stop storage mode"
        assert view.storage_text.cget("text") == f"Target 3.80 V · bleeding cells 1, 3, 5, 7, 9, {p.CELLS}"
        view.storage_button.invoke()
        view.pump()
        assert link.sent[-1] == bytes((0x1E, 3, 0, 0))
        link.events.put(("frame", p.decode(a9[:4] + bytes((0,)) + a9[5:])))
        view.pump()
        assert view.storage_button.cget("text") == "Start storage mode" and not view.storage_text.cget("text")

        # Pack voltage gain: meter reading in volts, or back to the factory trim
        page = view.calibration_page
        assert bool(page.pack_frame.winfo_manager()) == features.BMS_PACK_GAIN_CAL_ENABLED
        page._stop_poll()
        page.busy = False
        page.pack_var.set("abc")
        page.calibrate_pack()
        assert link.pack_calls == [] and "volts" in page.status_var.get()
        page.pack_var.set("50.10")
        page.calibrate_pack()
        view.pump()
        assert link.pack_calls == [50100] and "Submitted!" in page.status_var.get()
        assert "New: 34058" in page.pack_info_var.get() and "49.86 V" in page.pack_info_var.get()
        page._stop_poll()
        page.busy = False
        page.calibrate_pack(factory=True)
        view.pump()
        assert link.pack_calls == [50100, None]

        # Firmware capability bits in 0xAD disable panels cleanly
        ad = struct.pack("<BBHHHBBBBHB4BB", 0xAD, 1, 1, 0, 0, 0, 1, 2, 125, 0, 0xFF, 0, 0, 0, 0, 0x81)
        link.events.put(("frame", p.decode(ad)))
        view.pump()
        assert str(view.calibration_page.apply_btn.cget("state")) == "disabled"
        assert str(view.sw1_bar.button.cget("state")) == "disabled"
    finally:
        root.destroy()


def test_gui_pages_disabled():
    orig = features.BMS_SW1_TEST_CMD_ENABLED
    try:
        features.BMS_SW1_TEST_CMD_ENABLED = False
        root = tk.Tk()
        root.withdraw()
        try:
            view = Dashboard(root, TestLink())
            titles = [view.tabs.tab(i, "text") for i in range(view.tabs.index("end"))]
            assert titles == [
                "Overview", "Details", "Faults and recovery", "Board and events",
                "Configuration", "Protection thresholds", "Current Calibration",
            ]
            assert view.sw1_bar is None
            assert view.soc_test_page is None
            assert view.fault_inject_page is None
            assert view.storage_test_page is None
            assert view.calibration_page is not None
            assert view.protection.table.exists("packOvTrip10mV")
            assert view.protection.table.exists("packUvTrip10mV")
            adv = p.advert({p.COMPANY_ID: bytes((4, 0x80, 50)) + bytes(13) + bytes((1, 2))})
            assert adv is not None and adv.product_id == 2 and p.PRODUCT_IDS[adv.product_id] == "Falcon"
        finally:
            root.destroy()
    finally:
        features.BMS_SW1_TEST_CMD_ENABLED = orig


if __name__ == "__main__":
    test_pack_calibration_protocol()
    test_storage_protocol()
    test_calibration_math()
    test_gui_pages_enabled()
    test_gui_pages_disabled()
    print("Dashboard, SW1/SOC test & calibration GUI checks passed")
