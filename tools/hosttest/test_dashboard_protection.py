"""Exercise the dashboard's direct-write protection editor with delayed BLE responses."""
import sys
import tkinter as tk
from concurrent.futures import Future
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from bms_dashboard.protection import FIELDS, ProtectionPanel


class Board:
    def __init__(self):
        self.saves = []

    def read_thresholds(self):
        self.future = Future()
        return self.future

    def save_threshold(self, field, value):
        self.saves.append((field, value))
        return self.read_thresholds()


def test_editor():
    board = Board()
    root = tk.Tk()
    root.withdraw()
    try:
        view = ProtectionPanel(root, board, lambda future, fn: future.add_done_callback(fn))
        view.set_connected(True)
        assert view.save_button.instate(["disabled"])
        view.read()
        old_session = board.future
        view.set_connected(False)
        view.set_connected(True)
        values = {field: 0 for field in FIELDS}
        values["covTripMv"] = 4250
        old_session.set_result(values)
        assert view.save_button.instate(["disabled"])
        view.read()
        board.future.set_result(values)
        assert view.entry.get() == "4250"
        view.save()
        assert board.saves == []
        view.entry.delete(0, tk.END)
        view.entry.insert(0, "4240")
        with patch("tkinter.messagebox.askyesno", return_value=False):
            view.save()
        assert board.saves == []
        with patch("tkinter.messagebox.askyesno", return_value=True):
            view.save()
        assert board.saves == [(0, 4240)]
        assert view.save_button.instate(["disabled"])
        board.future.set_result({**values, "covTripMv": 4240})
        assert view.table.set("covTripMv", "value") == "4240"
        assert "verified" in view.message.get()
        view.read()
        board.future.set_exception(RuntimeError("Connection lost"))
        assert view.save_button.instate(["disabled"])
        # Current-sense 18-field response and voltage-only 12-field lockout.
        view.read()
        board.future.set_result({**values, "occTrip10mA": 3500, "ocd2DelayMs": 7})
        assert view.table.set("occTrip10mA", "value") == "3500"
        view.table.selection_set("occTrip10mA")
        view._select()
        assert not view.save_button.instate(["disabled"])
        view.entry.delete(0, tk.END)
        view.entry.insert(0, "4000")
        with patch("tkinter.messagebox.askyesno", return_value=True):
            view.save()
        assert board.saves[-1] == (12, 4000)
        board.future.set_result({**values, "occTrip10mA": 4000, "ocd2DelayMs": 7})
        view.read()
        board.future.set_result(values)  # voltage-only build omits current fields
        assert view.table.set("occTrip10mA", "value") == "N/A (voltage)"
        view.table.selection_set("occTrip10mA")
        view._select()
        assert view.save_button.instate(["disabled"])
    finally:
        root.destroy()


if __name__ == "__main__":
    test_editor()
    print("Dashboard protection editor checks passed")
