"""Live measurements from the firmware's sequenced compact telemetry stream."""
import struct
import time
import tkinter as tk
from datetime import datetime, timezone

from . import protocol as p

if __package__ == "bms_dashboard":  # python tools/bms_dashboard
    from bms_compact_cli import decode
else:  # python -m tools.bms_dashboard
    from ..bms_compact_cli import decode

USAGE_STATUS = {0: "hourly checkpoint", 1: "record unreadable; counting this boot",
                2: "checkpoint write failed"}
# A cell set (0xA1, 0xA2, 0xA3, then 0xAF and 0xA7) normally completes every 1.7 s,
# 3.0 s when the 0xA8..0xAB frames run; command answers and fault log reads delay it further.
CELL_SET_STALE_S = 6.0


class LivePanel(tk.Frame):
    """Tk-thread-only view; receive() takes one unmodified notification."""

    def __init__(self, parent, link=None, later=None):
        from .app import Card, COLORS, FONT, FONT_SMALL, KeyValues

        super().__init__(parent, bg=COLORS["bg"])
        self.link = link
        self.later = later
        self.connected = False
        self.columnconfigure(0, weight=3)
        self.columnconfigure(1, weight=2)
        self.rowconfigure(1, weight=1)
        pack = Card(self, "Pack")
        pack.grid(row=0, column=0, sticky="nsew", padx=(10, 4), pady=(10, 4))
        self.pack_values = KeyValues(pack.body, [
            "Stack voltage", "Cell delta (AFE)", "Cell sum (AFE)", "SOC", "Battery chart",
            "Simulated current", "AFE sleep", "AFE cycles",
        ])

        board = Card(self, "Board telemetry")
        board.grid(row=0, column=1, rowspan=3, sticky="nsew", padx=(4, 10), pady=(10, 4))
        self.board = KeyValues(board.body, [
            "MCU uptime", "Peak SWI", "Heap", "BLE app stack", "Notification failures",
            "Usage", "Inputs", "Estimator", "Safety status", "Board clock",
        ])
        actions = tk.Frame(board.body, bg=COLORS["card"])
        actions.grid(row=10, column=0, columnspan=2, sticky="w", pady=(8, 0))
        self.read_clock_button = self._button(actions, "Read clock", lambda: self.request_clock(False))
        self.read_clock_button.pack(side="left", padx=(0, 6))
        self.sync_clock_button = self._button(actions, "Sync to this PC", lambda: self.request_clock(True))
        self.sync_clock_button.pack(side="left")

        cells = Card(self, "Cell voltages")
        cells.grid(row=1, column=0, sticky="nsew", padx=(10, 4), pady=4)
        self.cell_values = []
        for i in range(14):
            row, col = divmod(i, 7)
            cells.body.columnconfigure(col, weight=1, uniform="cell")
            tk.Label(cells.body, text=f"Cell {i + 1}", bg=COLORS["card"], fg=COLORS["muted"],
                     font=FONT_SMALL).grid(row=2 * row, column=col, pady=(3, 0))
            value = tk.Label(cells.body, bg=COLORS["card"], fg=COLORS["text"], font=FONT)
            value.grid(row=2 * row + 1, column=col, pady=(0, 4))
            self.cell_values.append(value)
        self.sample_age = tk.StringVar()
        self.sample_age_label = tk.Label(cells.body, textvariable=self.sample_age, bg=COLORS["card"],
                                         fg=COLORS["muted"], font=FONT_SMALL, anchor="w")
        self.sample_age_label.grid(row=4, column=0, columnspan=7, sticky="w")
        self.colors = COLORS
        self.stale = False

        temp = Card(self, "Temperatures")
        temp.grid(row=2, column=0, sticky="ew", padx=(10, 4), pady=4)
        self.temperature = KeyValues(temp.body, ["AFE die", "Thermistors"])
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
        self.usage_seconds = None
        self.usage_status = None
        self.stale = False
        for label in self.cell_values:
            label.configure(text="—", fg=self.colors["text"])
        self.sample_age_label.configure(fg=self.colors["muted"])
        for group in (self.pack_values, self.temperature, self.board):
            for key in group.values:
                group.set(key, "—")
        self.sample_age.set("Waiting for a complete cell set")

    def refresh(self):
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
                for label, mv in zip(self.cell_values, self.state.get("cells", [])):
                    label.configure(fg=self.colors["muted"] if stale else self._cell_color(mv))

    def _cell_color(self, mv):
        # The firmware sends 0 for an open wire or a channel not in the cell map.
        return self.colors["bad"] if mv == 0 else self.colors["text"]

    def receive(self, raw):
        if len(raw) != 20 or raw[0] not in (0xA1, 0xA2, 0xA3, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAF):
            return
        kind = raw[0]
        decode(raw, self.state)
        s = self.state
        if kind == 0xA3:
            self.board.set("Safety status", f"A 0x{raw[2]:02X} · B 0x{raw[3]:02X} · C 0x{raw[4]:02X}")
            if s.get("seq") != raw[1] or not s.get("cells_complete"):
                return
            for value, mv in zip(self.cell_values, s["cells"]):
                value.configure(text=f"{mv / 1000:.3f} V", fg=self._cell_color(mv))
            self.stale = False
            self.sample_age_label.configure(fg=self.colors["muted"])
            self.pack_values.set("Stack voltage", f"{s['stack_mv'] / 1000:.2f} V")
            self.pack_values.set("AFE sleep", s["afe_sleep"])
            self.temperature.set("AFE die", f"{s['die_c']:.1f} °C")
            self.last_set = time.monotonic()
            self.last_sequence = raw[1]
            s["cells_complete"] = False  # A repeated status page cannot refresh the display.
            self.refresh()
        elif kind == 0xA6 and raw[2] in (p.CMD_SET_CLOCK, p.CMD_READ_CLOCK) and raw[3] == 0:
            self._show_clock(s["epoch"])
        elif kind == 0xAF:
            self.pack_values.set("Cell delta (AFE)", s["cell_delta"],
                                 "text" if s["cell_delta_valid"] else "warn")
            self.pack_values.set("Cell sum (AFE)", s["cell_sum"])
        elif kind == 0xA7:
            self.pack_values.set("Simulated current", f"{s['simulated_ma']} mA")
            self.pack_values.set("AFE cycles", str(s["cycles"]))
            self.board.set("MCU uptime", f"{s['uptime_ms'] / 1000:.2f} s")
            self.board.set("Peak SWI", f"{s['peak_us']} µs")
            failures = s["notify_failures"]
            self.board.set("Notification failures", str(failures), "warn" if failures else "text")
        elif kind == 0xA8:
            self.board.set("Heap", f"{s['heap_free']} B free · minimum {s['heap_min']} B")
            self.board.set("BLE app stack", f"{s['stack_min']} B minimum free")
            self.usage_status = s["usage_status"]
            self._show_usage()
        elif kind == 0xA9:
            self.pack_values.set("SOC", f"{s['soc']}%" if s["model_ready"] else "Awaiting valid samples")
            self.pack_values.set("Battery chart", s["chart_label"] if s["model_ready"] else "Awaiting valid samples")
            self.board.set("Estimator", str(s["estimator"]))
            self.board.set("Inputs", f"ALERT edges {s['alert_edges']} · SW1 held {s['button_seconds']} s")
            self.usage_seconds = s["usage_seconds"]
            self._show_usage()
        elif kind == 0xAA:
            self.temperature.set("Thermistors", s["thermistors"])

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

    def request_clock(self, sync: bool) -> None:
        """Read the board clock, or set it from this PC. Runs the answer on the Tk thread."""
        if self.link is None or self.later is None or not self.connected:
            return
        payload = p.clock_set_command(int(time.time())) if sync else p.clock_read_command()
        self.later(self.link.send(payload), self._clock_done)

    def _clock_done(self, done) -> None:
        try:
            ack = done.result()
        except Exception as exc:
            self.board.set("Board clock", f"request failed: {exc}", "bad")
            return
        if not ack.ok:
            self.board.set("Board clock", p.ACK_RESULTS.get(ack.result, str(ack.result)), "bad")
            return
        try:
            self._show_clock(p.clock_epoch(ack))
        except (ValueError, struct.error) as exc:
            self.board.set("Board clock", f"bad answer: {exc}", "bad")
