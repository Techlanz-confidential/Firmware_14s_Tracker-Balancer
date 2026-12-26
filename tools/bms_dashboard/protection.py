"""Protection thresholds stored by the firmware's 0x10 and 0x11 commands."""
from __future__ import annotations

import tkinter as tk
from tkinter import messagebox, ttk

if __package__.startswith("tools."):
    from ..bms_compact_cli import ALL_FIELDS, CURRENT_FIELDS, FIELDS, SIGNED
else:
    from bms_compact_cli import ALL_FIELDS, CURRENT_FIELDS, FIELDS, SIGNED

LABELS = {
    "covTripMv": ("Cell overvoltage trip", "mV"),
    "covClearMv": ("Cell overvoltage recovery", "mV"),
    "cuvTripMv": ("Cell undervoltage trip", "mV"),
    "cuvClearMv": ("Cell undervoltage recovery", "mV"),
    "covDelayMs": ("Overvoltage delay", "ms"),
    "cuvDelayMs": ("Undervoltage delay", "ms"),
    "fullChargeMv": ("Full-charge cell voltage", "mV"),
    "otTripDc": ("Overtemperature trip", "0.1 °C"),
    "otClearDc": ("Overtemperature recovery", "0.1 °C"),
    "utTripDc": ("Undertemperature trip", "0.1 °C"),
    "utClearDc": ("Undertemperature recovery", "0.1 °C"),
    "cellMap": ("Populated cell channels", "bit mask"),
    "occTrip10mA": ("Charge overcurrent trip", "10 mA"),
    "occDelayMs": ("Charge overcurrent delay (AFE)", "ms"),
    "ocd1Trip10mA": ("Discharge overcurrent trip", "10 mA"),
    "ocd1DelayMs": ("Discharge overcurrent delay (AFE)", "ms"),
    "ocd2Trip10mA": ("Fast discharge overcurrent trip (AFE)", "10 mA"),
    "ocd2DelayMs": ("Fast discharge overcurrent delay (AFE)", "ms"),
    "packOvTrip10mV": ("Pack overvoltage trip (FW)", "10 mV"),
    "packOvClear10mV": ("Pack overvoltage recovery (FW)", "10 mV"),
    "packUvTrip10mV": ("Pack undervoltage trip (FW)", "10 mV"),
    "packUvClear10mV": ("Pack undervoltage recovery (FW)", "10 mV"),
    "packOvDelayMs": ("Pack overvoltage delay (FW)", "ms"),
    "packUvDelayMs": ("Pack undervoltage delay (FW)", "ms"),
    "shutdownMv": ("Shutdown voltage, lowest cell (0 = off)", "mV"),
    "otDetectS": ("Overtemperature detect time", "s"),
    "otRecoveryS": ("Overtemperature recovery time", "s"),
    "utDetectS": ("Undertemperature detect time", "s"),
    "utRecoveryS": ("Undertemperature recovery time", "s"),
}


def _display(field: str, value: int) -> str:
    return f"0x{value:04X}" if field == "cellMap" else str(value)


class ProtectionPanel(ttk.Frame):
    def __init__(self, parent, link, later, on_record=None):
        super().__init__(parent, padding=12)
        self.link, self.later = link, later
        self.on_record = on_record
        self.connected = self.busy = False
        self.session = 0
        self.values = {}
        self.columnconfigure(0, weight=1)
        self.rowconfigure(0, weight=1)

        self.table = ttk.Treeview(self, columns=("field", "value", "unit"),
                                  show="headings", selectmode="browse", height=23, style="Dark.Treeview")
        for col, label, width in (("field", "Protection setting", 280), ("value", "Board value", 130),
                                  ("unit", "Unit", 100)):
            self.table.heading(col, text=label)
            self.table.column(col, width=width, stretch=col == "field")
        for field in ALL_FIELDS:
            label, unit = LABELS[field]
            self.table.insert("", "end", iid=field, values=(label, "—", unit))
        self.table.grid(row=0, column=0, sticky="nsew")
        self.table.selection_set(ALL_FIELDS[0])
        self.table.bind("<<TreeviewSelect>>", lambda _: self._select())

        controls = ttk.Frame(self)
        controls.grid(row=1, column=0, sticky="w", pady=8)
        self.read_button = ttk.Button(controls, text="Read thresholds", command=self.read)
        self.read_button.pack(side="left", padx=(0, 14))
        ttk.Label(controls, text="New value").pack(side="left", padx=(0, 4))
        self.entry = ttk.Entry(controls, width=12)
        self.entry.pack(side="left")
        self.save_button = ttk.Button(controls, text="Save selected threshold", command=self.save)
        self.save_button.pack(side="left", padx=8)
        self.message = tk.StringVar(value="Connect to the board to read protection thresholds.")
        ttk.Label(self, textvariable=self.message, wraplength=650).grid(row=2, column=0, sticky="w")
        self._controls()

    def set_connected(self, connected):
        if self.connected == connected:
            return
        self.connected = connected
        self.session += 1
        self.busy = False
        self._clear()
        self.message.set("Read thresholds to edit them." if connected else "Disconnected.")
        self._controls()

    def _clear(self):
        self.values.clear()
        for field in ALL_FIELDS:
            self.table.set(field, "value", "—")
        self._select()

    def _select(self):
        selection = self.table.selection()
        self.entry.configure(state="normal")
        self.entry.delete(0, tk.END)
        if selection and selection[0] in self.values:
            self.entry.insert(0, _display(selection[0], self.values[selection[0]]))
        elif selection and self.values and not self.busy:
            msg = ("Overcurrent limits need Build mode 2 (Configuration page). Read the thresholds again after changing it."
                   if selection[0] in CURRENT_FIELDS
                   else "This firmware does not have this setting.")
            self.message.set(msg)
        self._controls()

    def _controls(self):
        ready = self.connected and not self.busy
        selection = self.table.selection()
        editing = ready and bool(self.values) and bool(selection) and (selection[0] in self.values)
        self.read_button.configure(state="normal" if ready else "disabled")
        self.entry.configure(state="normal" if editing else "disabled")
        self.save_button.configure(state="normal" if editing else "disabled")

    def read(self):
        if self.connected and not self.busy:
            self._fetch(self.link.read_thresholds())

    def save(self):
        if not self.connected or self.busy or not self.values or not self.table.selection():
            return
        field = self.table.selection()[0]
        try:
            value = int(self.entry.get().strip(), 0)
            low, high = (-32768, 32767) if field in SIGNED else (0, 65535)
            if not low <= value <= high:
                raise ValueError
        except ValueError:
            self.message.set("Enter an integer in the displayed unit. Hexadecimal masks start with 0x.")
            return
        old = self.values[field]
        if value == old:
            self.message.set("The board already has that value.")
            return
        label, unit = LABELS[field]
        session = self.session
        confirmed = messagebox.askyesno("Save protection threshold",
            f"Change {label} from {_display(field, old)} to {_display(field, value)} ({unit})?\n\n"
            "The BMS must be in Standby. The board validates the value and writes it to NVM only in "
            "Configuration confirmation.\n\nAfter you click Yes, hold SW1 for 3 seconds within 12 s "
            "(production firmware, VWL_Vtg_1 0.6.30 and later). Builds without the SW1 check save it "
            "by themselves about 1 s later.",
            parent=self)
        if confirmed and self.connected and self.session == session and not self.busy:
            self._fetch(self.link.save_threshold(ALL_FIELDS.index(field), value), (field, value))

    def _fetch(self, future, expected=None):
        session = self.session
        self.busy = True
        self._controls()
        self.message.set("Hold SW1 for 3 s now (production firmware); waiting for Configuration confirmation…"
                         if expected else "Reading thresholds…")

        def done(result):
            if session != self.session:
                return
            self.busy = False
            try:
                values = result.result()
                if any(field not in values for field in FIELDS):
                    raise ValueError("Incomplete threshold set")
                self.values = dict(values)
                if self.on_record:
                    self.on_record("thresholds", self.values)
                for field in ALL_FIELDS:
                    missing = "Build mode 2 only" if field in CURRENT_FIELDS else "N/A (older FW)"
                    self.table.set(field, "value", _display(field, values[field]) if field in values else missing)
                self._select()
                if expected and values[expected[0]] != expected[1]:
                    self.message.set("Readback differs from the requested value. The table shows the board values.")
                else:
                    self.message.set("Saved and verified by readback." if expected else "Board thresholds loaded.")
            except Exception as exc:
                self._clear()
                self.message.set(f"{exc}. Read thresholds again before editing.")
            self._controls()

        self.later(future, done)
