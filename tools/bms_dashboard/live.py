"""Live measurements from the firmware's sequenced compact telemetry stream."""
import struct
import time
import tkinter as tk
from datetime import datetime, timezone

from . import protocol as p

if __package__ == "bms_dashboard":  # python tools/bms_dashboard
    from bms_compact_cli import CHART_STATES, decode, dio23_text  # noqa: F401 (dio23_text: app.py)
else:  # python -m tools.bms_dashboard
    from ..bms_compact_cli import CHART_STATES, decode, dio23_text  # noqa: F401 (dio23_text: app.py)

USAGE_STATUS = {0: "hourly checkpoint", 1: "record unreadable; counting this boot",
                2: "checkpoint write failed"}
# Command answers, slow pages, and historical log reads can space out cell sets.
CELL_SET_STALE_S = 8.0


class LivePanel(tk.Frame):
    """Tk-thread-only view; receive() takes one unmodified notification."""

    def __init__(self, parent, link=None, later=None):
        from .app import Card, COLORS, FONT_MONO_VALUE, FONT_SMALL, KeyValues

        super().__init__(parent, bg=COLORS["bg"])
        self.link = link
        self.later = later
        self.connected = False
        self.columnconfigure(0, weight=3, uniform="live_col")
        self.columnconfigure(1, weight=2, uniform="live_col")
        self.rowconfigure(1, weight=1)
        pack = Card(self, "Pack")
        pack.grid(row=0, column=0, sticky="nsew", padx=(10, 4), pady=(10, 4))
        self.pack_values = KeyValues(
            pack.body,
            [
                "Stack voltage", "Cell delta (AFE)", "Cell sum (AFE)", "SOC", "Battery chart",
                "Cycles",
                "Current (CC3)", "CC3 raw", "Partial cycles", "DIO23", "AFE sleep",
                "AFE cycles",
            ],
            multiline=("Cell delta (AFE)", "Battery chart", "AFE sleep"),
            mono=("Stack voltage", "Cell sum (AFE)", "SOC", "Cycles", "Current (CC3)", "CC3 raw",
                  "Partial cycles", "AFE cycles"),
        )

        board = Card(self, "Board telemetry")
        board.grid(row=0, column=1, sticky="nsew", padx=(4, 10), pady=(10, 4))
        self.board = KeyValues(
            board.body,
            [
                "Firmware", "MCU uptime", "Notification failures",
                "Usage", "Safety status", "Board clock",
            ],
            multiline=("Usage",),
            mono=("Firmware", "MCU uptime", "Notification failures", "Safety status", "Board clock"),
        )
        actions = tk.Frame(board.body, bg=COLORS["card"])
        actions.grid(row=len(self.board.values), column=0, columnspan=2, sticky="w", pady=(8, 0))
        self.actions = actions
        clock_row = tk.Frame(actions, bg=COLORS["card"])
        clock_row.pack(fill="x", anchor="w")
        self.read_clock_button = self._button(clock_row, "Read clock", lambda: self.request_clock(False))
        self.read_clock_button.pack(side="left", padx=(0, 6))
        self.sync_clock_button = self._button(clock_row, "Sync to this PC", lambda: self.request_clock(True))
        self.sync_clock_button.pack(side="left")

        # Cells and temperatures have their own page (the app adds cells_page as a tab): the Pack card is tall.
        self.cells_page = tk.Frame(parent, bg=COLORS["bg"])
        self.cells_page.columnconfigure(0, weight=1)
        cells = Card(self.cells_page, "Cell voltages")
        cells.grid(row=0, column=0, sticky="new", padx=10, pady=(10, 4))
        self.cell_values = []
        self._cell_cache = [None] * 14
        for i in range(14):
            row, col = divmod(i, 7)
            cells.body.columnconfigure(col, weight=1, uniform="cell")
            tk.Label(cells.body, text=f"Cell {i + 1}", bg=COLORS["card"], fg=COLORS["muted"],
                     font=FONT_SMALL).grid(row=2 * row, column=col, sticky="ew", pady=(3, 0))
            value = tk.Label(cells.body, bg=COLORS["card"], fg=COLORS["text"], font=FONT_MONO_VALUE,
                             width=8, anchor="center")
            value.grid(row=2 * row + 1, column=col, sticky="ew", pady=(0, 4))
            self.cell_values.append(value)
        self.sample_age = tk.StringVar()
        self.sample_age_label = tk.Label(cells.body, textvariable=self.sample_age, bg=COLORS["card"],
                                         fg=COLORS["muted"], font=FONT_SMALL, anchor="w")
        self.sample_age_label.grid(row=4, column=0, columnspan=7, sticky="ew")
        self.colors = COLORS
        self.stale = False

        temp = Card(self.cells_page, "Temperatures")
        temp.grid(row=1, column=0, sticky="new", padx=10, pady=4)
        self.temperature = KeyValues(
            temp.body,
            ["AFE die", "Thermistors"],
            multiline=("Thermistors",),
            mono=("AFE die",),
        )
        self.reset()
        self.set_connected(False)

    def _button(self, parent, text, command):
        from .app import COLORS, FONT_SMALL

        return tk.Button(parent, text=text, command=command, bg=COLORS["chip_off"], fg=COLORS["text"],
                         activebackground="#30363d", activeforeground=COLORS["text"], relief="flat",
                         font=FONT_SMALL, padx=12, pady=4, cursor="hand2", disabledforeground="#484f58")

    def set_connected(self, connected: bool) -> None:
        self.connected = connected
        state = "normal" if connected and self.link is not None else "disabled"
        self.read_clock_button.configure(state=state)
        self.sync_clock_button.configure(state=state)

    def reset(self):
        self.state = {}
        self.last_set = None
        self.last_sequence = None
        self.uptime_anchor = None
        self.uptime_seconds_sample = None
        self.published_cells = {}
        self.usage_seconds = None
        self.usage_status = None
        self.stale = False
        self._cell_cache = [(None, None)] * 14
        for label in self.cell_values:
            label.configure(text="—", fg=self.colors["text"])
        self.sample_age_label.configure(fg=self.colors["muted"])
        for group in (self.pack_values, self.temperature, self.board):
            for key in group.values:
                group.set(key, "—")
        self.sample_age.set("Waiting for a complete cell set")

    def uptime(self):
        if self.uptime_anchor is None:
            return None, False
        ms, received = self.uptime_anchor
        age = max(0, time.monotonic() - received)
        return int(ms / 1000 + min(age, CELL_SET_STALE_S)), age > CELL_SET_STALE_S

    def refresh(self):
        seconds, stale_time = self.uptime()
        if seconds is not None:
            display = f"{seconds} s" + (" · stale" if stale_time else "")
            if self.board.get("MCU uptime") != display:
                self.board.set("MCU uptime", display, "warn" if stale_time else "text")
        if self.last_set is not None:
            age = time.monotonic() - self.last_set
            stale = age > CELL_SET_STALE_S
            text = f"Last complete set #{self.last_sequence} · {int(age)} s ago"
            if stale:
                text = "STALE: " + text + " (values below are old)"
            if self.sample_age.get() != text:
                self.sample_age.set(text)
            if stale != self.stale:  # dim the readings while they are old
                self.stale = stale
                self.sample_age_label.configure(fg=self.colors["warn" if stale else "muted"])
                for idx, (label, mv) in enumerate(zip(self.cell_values, self.state.get("cells", []))):
                    fg = self.colors["muted"] if stale else self._cell_color(mv)
                    label.configure(fg=fg)
                    if idx < len(self._cell_cache):
                        self._cell_cache[idx] = (self._cell_cache[idx][0], fg)

    def _cell_color(self, mv):
        # The firmware sends 0 for an open wire or a channel not in the cell map.
        return self.colors["bad"] if mv == 0 else self.colors["text"]

    def receive(self, raw, received=None):
        if len(raw) != 20 or raw[0] not in (0xA1, 0xA2, 0xA3, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAF, 0xB1, 0xB2, 0xB3, 0xB4):
            return
        kind = raw[0]
        if received is None:
            received = time.monotonic()
        decode(raw, self.state)
        s = self.state
        if kind == 0xA3:
            self.uptime_seconds_sample = int.from_bytes(raw[16:20], "little")
            seconds, stale = self.uptime()
            if seconds is None or stale or abs(seconds - self.uptime_seconds_sample) > 2:
                self.uptime_anchor = self.uptime_seconds_sample * 1000, received
                self.refresh()
            self.board.set("Safety status", f"A 0x{raw[2]:02X} · B 0x{raw[3]:02X} · C 0x{raw[4]:02X}")
            if s.get("seq") != raw[1] or not s.get("cells_complete"):
                return
            for idx, (value, mv) in enumerate(zip(self.cell_values, s["cells"])):
                text = f"{mv / 1000:.3f} V"
                fg = self._cell_color(mv)
                entry = (text, fg)
                if self._cell_cache[idx] != entry:
                    self._cell_cache[idx] = entry
                    value.configure(text=text, fg=fg)
            if self.stale:
                self.stale = False
                self.sample_age_label.configure(fg=self.colors["muted"])
            self.pack_values.set("Stack voltage", f"{s['stack_mv'] / 1000:.2f} V")
            self.pack_values.set("AFE sleep", s["afe_sleep"])
            self.temperature.set("AFE die", f"{s['die_c']:.1f} °C")
            self.last_set = received
            self.last_sequence = raw[1]
            self.published_cells = {f"cell_{i}_mv": mv for i, mv in enumerate(s["cells"], 1)}
            self.published_cells.update(cell_set_seq=raw[1], stack_mv=s["stack_mv"], die_c=s["die_c"],
                                        battery_status=s["batt"], alarm_status=s["alarm"], afe_sleep=s["afe_sleep"])
            s["cells_complete"] = False  # A repeated status page cannot refresh the display.
            self.refresh()
        elif kind == 0xA6 and raw[2] in (p.CMD_SET_CLOCK, p.CMD_READ_CLOCK) and raw[3] == 0:
            self._show_clock(s["epoch"])
        elif kind == 0xAF:
            self.pack_values.set("Cell delta (AFE)", s["cell_delta"],
                                 "text" if s["cell_delta_valid"] else "warn")
            self.pack_values.set("Cell sum (AFE)", s["cell_sum"])
        elif kind == 0xA7:
            self.pack_values.set("AFE cycles", str(s["cycles"]))
            if int.from_bytes(raw[14:16], "little", signed=True) != -32768:  # current in every set (~2 s)
                self.pack_values.set("Current (CC3)", s["current_display"])
            ms = s["uptime_ms"]
            if self.uptime_seconds_sample is not None:
                # A7 milliseconds wrap after 49.7 days. A3 supplies full uptime seconds.
                ms += round((self.uptime_seconds_sample * 1000 - ms) / 2**32) * 2**32
            self.uptime_anchor = ms, received
            self.refresh()
            failures = s["notify_failures"]
            self.board.set("Notification failures", str(failures), "warn" if failures else "text")
        elif kind == 0xA8:
            self.usage_status = s["usage_status"]
            self._show_usage()
        elif kind == 0xA9:
            self.pack_values.set("SOC", f"{s['soc']}%" if s["model_ready"] else "Awaiting valid samples")
            self.pack_values.set("Battery chart", s["chart_label"] if s["model_ready"] else "Awaiting valid samples")
            self.usage_seconds = s["usage_seconds"]
            self._show_usage()
        elif kind == 0xB3:
            if "current_display" in s:
                self.pack_values.set("Current (CC3)", s["current_display"])
            self.pack_values.set("DIO23", s["dio23"])
        elif kind == 0xB4:
            if "current_display" in s:
                self.pack_values.set("Current (CC3)", s["current_display"])
            self.pack_values.set("CC3 raw", s["cc3_raw"])
        elif kind == 0xAA:
            self.temperature.set("Thermistors", s["thermistors"])
        elif kind == 0xB1:
            self.pack_values.set("Partial cycles", f"{s['partial_cycles']:.3f}")
            # V003 Vxx_asw_cycle_count: whole count restored at boot; partial progress is volatile.
            self.pack_values.set("Cycles", f"{s['matlab_cycle_count']:g}")
    def _show_usage(self) -> None:
        if self.usage_seconds is None:
            return
        text = f"{self.usage_seconds / 3600:.2f} h"
        tone = "text"
        if self.usage_status is not None:
            text += f" ({USAGE_STATUS.get(self.usage_status, 'storage status unknown')})"
            tone = "text" if self.usage_status == 0 else "warn"
        self.board.set("Usage", text, tone)

    def _show_clock(self, epoch: int) -> None:
        if epoch == 0:
            self.board.set("Board clock", "not synchronized", "warn")
            return
        if not 1 <= epoch <= p.CLOCK_MAX:
            self.board.set("Board clock", f"out of range ({epoch})", "bad")
            return
        stamp = datetime.fromtimestamp(epoch, timezone.utc).isoformat()
        self.board.set("Board clock", stamp)

    def request_clock(self, sync: bool, set_if_unset: bool = False) -> None:
        """Read the board clock, or set it from this PC. Runs the answer on the Tk thread.

        set_if_unset: after a read that finds the clock not set, set it from this PC (the
        board writes no fault record without a real time, from firmware 0.6.32)."""
        if self.link is None or self.later is None or not self.connected:
            return
        payload = p.clock_set_command(int(time.time())) if sync else p.clock_read_command()
        follow = set_if_unset and not sync
        self.later(self.link.send(payload), lambda done: self._clock_done(done, follow))

    def _clock_done(self, done, set_if_unset: bool = False) -> None:
        try:
            ack = done.result()
        except Exception as exc:
            self.board.set("Board clock", f"request failed: {exc}", "bad")
            return
        if not ack.ok:
            self.board.set("Board clock", p.ACK_RESULTS.get(ack.result, str(ack.result)), "bad")
            return
        try:
            epoch = p.clock_epoch(ack)
        except (ValueError, struct.error) as exc:
            self.board.set("Board clock", f"bad answer: {exc}", "bad")
            return
        self._show_clock(epoch)
        if set_if_unset and epoch == 0:
            self.request_clock(True)
