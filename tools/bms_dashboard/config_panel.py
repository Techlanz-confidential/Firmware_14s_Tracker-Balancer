"""Read and stage the firmware's device configuration over BLE; one-point current calibration."""
import struct
import tkinter as tk
from tkinter import ttk

from . import features
from . import protocol as p


# Labels follow BmsConfig_Field order. Values use the same units as the wire record.
LABELS = (
    "Chemistry (LiHV, SSB, LiPo or Custom)", "Cells in series", "Capacity (mAh): LiHV 22000, SSB 30000", "Rated charge current (mA, information)",
    "Rated discharge current (mA, information)", "Balance start (mV)", "Balance stop (mV)",
    "Balance margin (mV)", "Minimum cell voltage for balancing (mV)", "Storage voltage (mV/cell)",
    "Automatic storage delay (min)", "Landing threshold 1 (0.1 V)", "Landing threshold 2 (0.1 V)",
    "BLE name", "Battery ID", "Password", "Cell {} offset (mV)", "Pack offset (mV)",
    "Shunt (0.1 micro-ohm)", "Calibration meter current (mA)", "Calibration AFE current (mA)",
    "NTC {} nominal resistance (ohm)", "NTC {} offset (°C)", "Active NTC count (1–6)", "Cell resistance (milliohm)",
    "Active balancing start (mV)", "Active balancing stop (mV)", "Passive balancing stop (mV)",
    "Protection recovery time (ms)", "Charge overtemperature delay (ms)",
    "Cell OV warning (mV)", "Cell UV warning (mV)",
    "Overtemperature warning (0.1 degC)", "Undertemperature warning (0.1 degC)",
    "Pack OV warning (10 mV)", "Pack UV warning (10 mV)",
    "Warning detection delay (ms)", "Warning recovery delay (ms)",
    None, "Build mode (1 = voltage, 2 = current)",
)


CAL_MIN_MA = 2000          # below this the shunt voltage is too small for a useful calibration
CAL_SAMPLES = 16           # BMS current polls, one every CAL_POLL_MS (frames arrive about every 2 s)
CAL_POLL_MS = 500
CAL_MAX_SPREAD = 0.05      # the current must stay within 5 % while sampling


def calibration_pair(meter_a: float, samples: list) -> tuple[int, int]:
    """(meter mA, BMS mA) as magnitudes from a meter reading in A and BMS current samples in mA."""
    if any(s is None for s in samples) or not samples:
        raise ValueError("No BMS current reading yet. Wait for live telemetry.")
    if not (all(s > 0 for s in samples) or all(s < 0 for s in samples)):
        raise ValueError("The BMS current changed direction while sampling. Keep the current steady.")
    mean = sum(samples) / len(samples)
    if (max(samples) - min(samples)) > CAL_MAX_SPREAD * abs(mean):
        raise ValueError("The BMS current moved more than 5 % while sampling. Keep the current steady.")
    meter_ma, bms_ma = round(abs(meter_a) * 1000), round(abs(mean))
    if meter_ma < CAL_MIN_MA or bms_ma < CAL_MIN_MA:
        raise ValueError(f"Calibrate with at least {CAL_MIN_MA / 1000:g} A flowing.")
    if not 0.25 < bms_ma / meter_ma < 4:
        raise ValueError("The BMS and meter readings differ by more than 4x. Check the meter.")
    return meter_ma, bms_ma


class ConfigPanel(ttk.Frame):
    def __init__(self, parent, link, later, on_record=None, current_ma=None, on_loaded=None, show_inline_cal=False):
        super().__init__(parent, padding=10)
        self.link, self.later = link, later
        self.on_record = on_record
        self.on_loaded = on_loaded
        self.current_ma = current_ma  # callable: latest BMS (CC3) current in mA, or None
        self.show_inline_cal = bool(show_inline_cal)
        self.sampling = False
        self.connected = self.busy = self.staged_view = False
        self.generation = 0
        self.poll = None
        self.status = None
        self.record = {}
        self.note = tk.StringVar(value="Connect to a board to read its configuration.")
        self.mode = tk.StringVar(value="Configuration")
        self.value = tk.StringVar()
        toolbar = ttk.Frame(self)
        toolbar.pack(fill="x")
        self.read_live = ttk.Button(toolbar, text="Read live", command=lambda: self.read(False))
        self.read_staged = ttk.Button(toolbar, text="Read staged", command=lambda: self.read(True))
        self.submit = ttk.Button(toolbar, text="Submit changes", command=lambda: self.commit(True))
        self.discard = ttk.Button(toolbar, text="Discard changes", command=lambda: self.commit(False))
        for button in (self.read_live, self.read_staged, self.submit, self.discard):
            button.pack(side="left", padx=(0, 5))
        ttk.Label(self, textvariable=self.mode).pack(anchor="w", pady=(8, 2))
        grid = ttk.Frame(self)
        grid.pack(expand=True, fill="both")
        self.table = ttk.Treeview(grid, columns=("value", "access"), selectmode="browse",
                                  show="tree headings", style="Dark.Treeview", height=12)
        for column, label, width in (("#0", "Field", 270), ("value", "Board value", 150),
                                     ("access", "Access", 85)):
            self.table.heading(column, text=label, anchor="w")
            self.table.column(column, width=width, minwidth=65, anchor="w")
        scroll = ttk.Scrollbar(grid, orient="vertical", command=self.table.yview)
        self.table.configure(yscrollcommand=scroll.set)
        scroll.pack(side="right", fill="y")
        self.table.pack(side="left", expand=True, fill="both")
        self.table.bind("<<TreeviewSelect>>", lambda _: self.select())
        edit = ttk.Frame(self)
        edit.pack(fill="x", pady=6)
        ttk.Label(edit, text="New value").pack(side="left")
        self.entry = ttk.Entry(edit, textvariable=self.value, width=28)
        self.entry.pack(side="left", padx=6)
        self.stage = ttk.Button(edit, text="Stage field", command=self.stage_selected)
        self.stage.pack(side="left")
        self.calibrate = None
        self.meter_entry = None
        self.meter = tk.StringVar()
        if self.show_inline_cal:
            cal = ttk.Frame(self)
            cal.pack(fill="x", pady=(0, 6))
            ttk.Label(cal, text="Current calibration: clamp meter reading (A)").pack(side="left")
            self.meter_entry = ttk.Entry(cal, textvariable=self.meter, width=10)
            self.meter_entry.pack(side="left", padx=6)
            self.calibrate = ttk.Button(cal, text="Calibrate current", command=self.start_calibration)
            self.calibrate.pack(side="left")
        ttk.Label(self, textvariable=self.note, wraplength=680).pack(anchor="w")
        self.controls()

    def set_connected(self, connected):
        if self.connected == connected:
            return
        self.generation += 1
        self.connected, self.busy, self.sampling = connected, False, False
        self._stop_poll()
        self.status, self.record = None, {}
        self.mode.set("Configuration")
        self.table.delete(*self.table.get_children())
        self.value.set("")
        self.note.set("Read live to see the settings used by this board." if connected else
                      "Disconnected. Reconnect and read the board before editing.")
        self.controls()

    def _stop_poll(self):
        if self.poll is not None:
            self.after_cancel(self.poll)
            self.poll = None

    def _request(self, start, callback):
        if not self.connected or self.busy:
            return
        self._stop_poll()
        generation = self.generation
        self.busy = True
        self.controls()

        def finished(future):
            if generation != self.generation:
                return
            self.busy = False
            try:
                result = future.result()
                if isinstance(result, p.Ack) and not result.ok:
                    raise ValueError(p.ACK_RESULTS.get(result.result, f"Board error {result.result}"))
                callback(result)
            except Exception as exc:
                self.status = None
                self.note.set(f"{exc}. Read the board again before editing.")
            self.controls()

        try:
            self.later(start(), finished)
        except Exception as exc:
            self.busy = False
            self.status = None
            self.note.set(str(exc))
            self.controls()

    def read(self, staged=False, message=""):
        self.note.set("Reading configuration pages from the board…")
        def loaded(result):
            self.status, self.record = result
            self.staged_view = staged
            if self.on_record:
                self.on_record("staged_configuration" if staged else "live_configuration", self.record)
            if not staged and self.on_loaded:
                self.on_loaded(self.record, self.status)
            self.mode.set(f"{'Staged' if staged else 'Live'} configuration · NV generation {self.status.sequence}")
            self.populate()
            self.note.set(message or p.CFG_STATES.get(self.status.state, "Unknown edit state"))
            if self.status.state == 2:
                self._wait_confirm(self.status)
        self._request(lambda: self.link.read_record(staged), loaded)

    def writable(self, field):
        return field != 15 and (field not in (18, 19, 20) or self.status.shunt_cal_enabled)

    def populate(self):
        previous = self.table.selection()
        self.table.delete(*self.table.get_children())
        for field, name, kind, count in p.CFG_FIELDS:
            if field >= len(LABELS) or LABELS[field] is None:  # The firmware can include fields outside this editor.
                continue
            if field >= 38 and self.status.version < 6:
                continue
            if field >= 25 and self.status.version < 2:
                continue
            if field >= 28 and self.status.version < 3:
                continue
            if field >= 30 and self.status.version < 5:
                continue
            values = self.record[name]
            if kind == "s" or count == 1:
                values = [values]
            for index, value in enumerate(values):
                if field == 16 and index >= 12:  # the record has 14 offsets, the pack 12 cells
                    break
                if field == 15:
                    value = "Set (hidden)" if self.status.has_password else "Unset"
                self.table.insert("", "end", iid=f"{field}.{index}", text=LABELS[field].format(index+1),
                                  values=(value, "Editable" if self.writable(field) else "Read only"))
        current = previous[0] if previous and self.table.exists(previous[0]) else "0.0"
        self.table.selection_set(current)
        self.table.see(current)
        self.select()

    def select(self):
        selected = self.table.selection()
        self.value.set(self.table.set(selected[0], "value") if selected else "")
        self.controls()

    def controls(self):
        available = self.connected and not self.busy and not self.sampling
        selection = self.table.selection()
        state = self.status.state if self.status else None
        # A live read during an edit may differ from the editable staged copy.
        editable = bool(available and selection and (state == 0 or state == 1 and self.staged_view)
                        and self.writable(int(selection[0].split(".")[0])))
        for button, enabled in ((self.read_live, available), (self.read_staged, available),
                                (self.stage, editable), (self.entry, editable),
                                (self.submit, available and state == 1 and self.staged_view),
                                (self.discard, available and state in (1, 2))):
            button.configure(state="normal" if enabled else "disabled")
        if self.calibrate is not None and self.meter_entry is not None:
            can_calibrate = bool(available and self.status and state == 0 and self.status.shunt_cal_enabled
                                 and self.current_ma is not None)
            for widget in (self.calibrate, self.meter_entry):
                widget.configure(state="normal" if can_calibrate else "disabled")

    def start_calibration(self):
        """Average the BMS current for ~8 s, then send the meter/BMS pair; the board computes the shunt."""
        if self.calibrate.instate(["disabled"]):
            return
        try:
            meter_a = float(self.meter.get())
        except ValueError:
            self.note.set("Enter the clamp meter reading in amperes, e.g. 20.5.")
            return
        self.sampling = True
        self.controls()
        generation, samples = self.generation, []
        self.note.set("Sampling the BMS current for 8 s. Keep the current steady…")

        def sample():
            if generation != self.generation:
                return
            samples.append(self.current_ma())
            if len(samples) < CAL_SAMPLES:
                self.after(CAL_POLL_MS, sample)
                return
            self.sampling = False
            try:
                meter_ma, bms_ma = calibration_pair(meter_a, samples)
            except ValueError as exc:
                self.note.set(str(exc))
                self.controls()
                return
            if (meter_ma, bms_ma) == (self.record["currentCalClampMa"], self.record["currentCalAfeMa"]):
                self.note.set("Same readings as the stored calibration; nothing to change.")
                self.controls()
                return
            shunt = round(self.record["shuntUohmX10"] * bms_ma / meter_ma)
            self.note.set(f"Meter {meter_ma} mA, BMS {bms_ma} mA: shunt {self.record['shuntUohmX10']} -> "
                          f"{shunt} (0.1 µΩ). Submitting…")
            self._request(lambda: self.link.calibrate_current(meter_ma, bms_ma), lambda _: self._poll_status())

        self.after(CAL_POLL_MS, sample)

    def stage_selected(self):
        selected = self.table.selection()
        if not selected or self.stage.instate(["disabled"]):
            return
        field, index = map(int, selected[0].split("."))
        _, name, kind, _ = p.CFG_FIELDS[field]
        text = self.value.get()
        try:
            if kind == "s":
                if not text.isascii() or not text.isprintable():
                    raise ValueError("Use printable ASCII text.")
                if field == 13 and not text.startswith("Vouwl"):
                    raise ValueError("The board name must start with Vouwl.")
                value = text
            else:
                value = int(text, 16) if text.lower().startswith("0x") else int(text)
            p.config_write(field, value, index)  # validate size before sending a chunk
        except (ValueError, struct.error) as exc:
            self.note.set(str(exc))
            return
        prior = self.record[name]
        if value == (prior[index] if isinstance(prior, list) else prior):
            self.note.set("The displayed record already has this value.")
            return
        self.note.set("Staging field on the board…")
        self._request(lambda: self.link.stage_field(field, value, index),
                      lambda _: self.read(True, "Staged copy read back. Submit when ready."))

    def commit(self, submit):
        button = self.submit if submit else self.discard
        if button.instate(["disabled"]):
            return
        payload = p.config_submit() if submit else p.config_discard()
        def acknowledged(_):
            if submit:
                self.note.set("Submitting configuration changes to the board…")
                self._poll_status()
            else:
                self.read(False, "Changes discarded. Live configuration read back.")
        self._request(lambda: self.link.send(payload), acknowledged)

    def _poll_status(self):
        self.poll = None
        self._request(self.link.config_status, self._wait_confirm)

    def _wait_confirm(self, status):
        self.status = status
        if status.state == 2:
            self.note.set(f"Hold SW1 for 3 s now (production firmware). Waiting for Configuration confirmation "
                          f"(Standby only): {status.seconds_left} s remaining.")
            self.poll = self.after(400, self._poll_status)
        else:
            self.read(False, f"Board result: {p.CFG_RESULTS.get(status.result, 'unknown')}. Live values read back.")
