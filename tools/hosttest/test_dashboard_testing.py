"""Exercise temporary GUI testing pages, SW1 confirm, Storage mode, dummy fault injection,
and 5+5 point current calibration + conditional feature-flag hiding."""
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
        if cmd == p.CMD_TEST and payload[1] == p.TEST_FAULT_INJECT:
            self.seq += 1
            self.stored = min(p.LOG_DEPTH, self.stored + 1)
            extra = struct.pack("<IBBHHBBI", self.seq, self.stored, p.LOG_DEPTH, 0, 0, 2, 0, 0)
            return self.done(p.Ack(cmd, 0, extra))
        if cmd == 0x16:
            extra = struct.pack("<IBBHHBBI", self.seq, self.stored, p.LOG_DEPTH, 0, 0, 2, 0, 0)
            return self.done(p.Ack(0x16, 0, extra))
        return self.done(p.Ack(cmd, 0, bytes(16)))

    def apply_calibration(self, shunt_x10, meter_ma=0, bms_ma=0):
        self.cal_calls.append((shunt_x10, meter_ma, bms_ma))
        return self.done(p.Ack(p.CMD_CFG_COMMIT, 0, bytes(16)))

    def config_status(self):
        return self.done(p.ConfigStatus(2, 0, 1, 11, 1, 0x1234, 156, 10, False, True, 3))

    def read_log(self, age):
        return self.done((self.send(bytes((0x16, 0xFF, 0, 0))).result(), None))


def test_calibration_math():
    # Single charging point example from spec: Nominal 10 A, clamp observed 12 A at 110 uOhm base
    res = compute_multi_point_calibration(110.0, [CalibrationPoint("charge", 10.0, 10.0, 12.0)])
    assert abs(res.charge_ratio - (10.0 / 12.0)) < 1e-6
    assert res.discharge_ratio is None
    assert res.new_shunt_x10 == round(1100 * 10.0 / 12.0)

    # Multi-point charge + discharge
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

    # Shunt-only edit (no test points)
    res3 = compute_multi_point_calibration(125.0, [])
    assert res3.new_shunt_x10 == 1250 and res3.point_count == 0

    # Out-of-range validation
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
            "Live telemetry", "Cells and temperatures", "Faults and recovery",
            "Configuration", "Protection thresholds",
            "SOC Testing", "Fault Log Testing", "Storage Mode Testing", "Current Calibration",
        ]
        assert view.sw1_bar is not None
        assert len(view.calibration_page.rows) == 10  # 5 charge + 5 discharge

        link.events.put(("scan", "AA:BB", "VouwlBatt", -55, None))
        view.pump()
        view.toggle_connection()
        view.pump()
        view.pump()

        # SW1 button sends 0x1E 0x01 0 0
        view.sw1_bar.button.invoke()
        view.pump()
        assert p.sw1_confirm_command() in link.sent

        # Separate SOC Test button sends 0x1E 0x02 0 0
        view.soc_test_page.test_button.invoke()
        view.pump()
        assert p.soc_test_command() in link.sent

        # Storage Mode enter/exit + passive balance display on 0xA9
        view.storage_test_page.enter_btn.invoke()
        view.pump()
        assert p.storage_mode_command(True) in link.sent
        view.storage_test_page.exit_btn.invoke()
        view.pump()
        assert p.storage_mode_command(False) in link.sent
        a9 = struct.pack("<BBBxBBIHH2xI", 0xA9, 1, 55, 12, 1, 42, 0x0005, 3800, 100)
        link.events.put(("frame", p.decode(a9)))
        view.pump()
        assert "ACTIVE" in view.storage_test_page.mode_var.get()
        assert "VC1, VC3" in view.storage_test_page.bleed_var.get()
        assert "3800 mV/cell" in view.storage_test_page.target_var.get()

        # Dummy fault injection button sends 0x1E 0x04 0 0 and updates summary
        view.fault_inject_page.inject_button.invoke()
        view.pump()
        assert p.dummy_fault_command() in link.sent
        assert "11/125" in view.fault_inject_page.summary_var.get()

        # Calibration page 5+5 entry + shunt + Apply
        view.calibration_page.shunt_var.set("110.0")
        view.calibration_page.rows[("charge", 10)]["clamp_var"].set("12")
        view.calibration_page.apply_btn.invoke()
        view.pump()
        assert link.cal_calls[-1][0] == round(1100 * 10 / 12)
        assert "Submitted!" in view.calibration_page.status_var.get()

        # Firmware capability bits in 0xAD disable individual panels cleanly
        ad = struct.pack("<BBHHHBBBBHB4BB", 0xAD, 1, 1, 0, 0, 0, 1, 2, 125, 0, 0xFF, 0, 0, 0, 0, 0x81)
        link.events.put(("frame", p.decode(ad)))
        view.pump()
        assert str(view.fault_inject_page.inject_button.cget("state")) == "disabled"
        assert str(view.calibration_page.apply_btn.cget("state")) == "disabled"
        assert str(view.sw1_bar.button.cget("state")) == "disabled"
    finally:
        root.destroy()


def test_gui_pages_disabled():
    orig = (features.ENABLE_DUMMY_FAULT_INJECTION, features.ENABLE_CURRENT_CALIBRATION, features.ENABLE_GUI_TEST_CONTROLS)
    try:
        features.ENABLE_DUMMY_FAULT_INJECTION = False
        features.ENABLE_CURRENT_CALIBRATION = False
        features.ENABLE_GUI_TEST_CONTROLS = False
        root = tk.Tk()
        root.withdraw()
        try:
            view = Dashboard(root, TestLink())
            titles = [view.tabs.tab(i, "text") for i in range(view.tabs.index("end"))]
            assert titles == [
                "Live telemetry", "Cells and temperatures", "Faults and recovery",
                "Configuration", "Protection thresholds",
            ]
            assert view.sw1_bar is None
            assert view.soc_test_page is None
            assert view.fault_inject_page is None
            assert view.storage_test_page is None
            assert view.calibration_page is None
            # Production Pack OV/UV threshold rows and Product ID advertising stay active when test tabs disabled.
            assert view.protection.table.exists("packOvTrip10mV")
            assert view.protection.table.exists("packUvTrip10mV")
            adv = p.advert({p.COMPANY_ID: bytes((4, 0x80, 50)) + bytes(13) + bytes((1, 2))})
            assert adv is not None and adv.product_id == 2 and p.PRODUCT_IDS[adv.product_id] == "Falcon"
        finally:
            root.destroy()
    finally:
        (features.ENABLE_DUMMY_FAULT_INJECTION, features.ENABLE_CURRENT_CALIBRATION, features.ENABLE_GUI_TEST_CONTROLS) = orig


if __name__ == "__main__":
    test_calibration_math()
    test_gui_pages_enabled()
    test_gui_pages_disabled()
    print("Temporary testing & calibration GUI checks passed")
