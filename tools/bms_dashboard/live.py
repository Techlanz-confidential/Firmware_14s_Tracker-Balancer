"""Live measurements from the firmware's sequenced compact telemetry stream."""
import struct
import time
import tkinter as tk
from datetime import datetime, timezone

from . import protocol as p
from .theme import (COLORS, FONT_CELL, FONT_SMALL, FONT_TINY, Card, KeyValues, Meter, StatTile, button, px)
from .trend import Trend

if __package__ == "bms_dashboard":  # python tools/bms_dashboard
    from bms_compact_cli import CHART_STATES, decode, dio23_text, set_pack  # noqa: F401 (dio23_text: app.py)
else:  # python -m tools.bms_dashboard
    from ..bms_compact_cli import CHART_STATES, decode, dio23_text, set_pack  # noqa: F401 (dio23_text: app.py)

USAGE_STATUS = {0: "hourly checkpoint", 1: "record unreadable; counting this boot",
                2: "checkpoint write failed"}
# Command answers, slow pages, and historical log reads can space out cell sets.
CELL_SET_STALE_S = 8.0


CELLS = p.CELLS
CELL_COLUMNS = (CELLS + 1) // 2  # two rows
BAR_LOW_MV, BAR_HIGH_MV = 3000, 4400  # range of the level bar in each cell tile
SPREAD_MARK_MV = 5                    # name the highest and lowest cell only from this spread up


class CellTile(tk.Frame):
    """One cell: number, voltage, level bar and distance from the pack average."""

    def __init__(self, parent, number: int):
        super().__init__(parent, bg=COLORS["raised"], highlightbackground=COLORS["raised"], highlightthickness=1)
        top = tk.Frame(self, bg=COLORS["raised"])
        top.pack(fill="x", padx=9, pady=(6, 0))
        tk.Label(top, text=f"Cell {number}", bg=COLORS["raised"], fg=COLORS["muted"], font=FONT_SMALL).pack(side="left")
        self.tag = tk.Label(top, text="", bg=COLORS["raised"], fg=COLORS["muted"], font=FONT_TINY, padx=4)
        self.tag.pack(side="right")
        self.value = tk.Label(self, text="—", bg=COLORS["raised"], fg=COLORS["text"], font=FONT_CELL, anchor="w")
        self.value.pack(fill="x", padx=9)
        self.meter = Meter(self, 4)
        self.meter.configure(bg=COLORS["bg"])
        self.meter.pack(fill="x", padx=9, pady=(3, 2))
        self.delta = tk.Label(self, text="", bg=COLORS["raised"], fg=COLORS["muted"], font=FONT_SMALL, anchor="w")
        self.delta.pack(fill="x", padx=9, pady=(0, 5))
        self._mark = None

    def mark(self, text: str, tone: str = "muted", bg: str = "raised", edge: str = "raised") -> None:
        if self._mark != (text, tone, bg, edge):
            self._mark = (text, tone, bg, edge)
            self.tag.configure(text=text, fg=COLORS[tone], bg=COLORS[bg])
            self.configure(highlightbackground=COLORS[edge], highlightcolor=COLORS[edge])


class LivePanel(tk.Frame):
    """Tk-thread-only view; receive() takes one unmodified notification."""

    def __init__(self, parent, link=None, later=None):
        super().__init__(parent, bg=COLORS["bg"])
        self.link = link
        self.later = later
        self.connected = False
        self.colors = COLORS
        self.stale = False
        self._build_overview()
        self._build_details(parent)
        self.reset()
        self.set_connected(False)

    def _build_overview(self) -> None:
        self.columnconfigure(0, weight=1)
        self.rowconfigure(2, weight=1)
        tiles = tk.Frame(self, bg=COLORS["bg"])
        tiles.grid(row=0, column=0, columnspan=2, sticky="ew", pady=(0, 10))
        self.tiles = {}
        for column, (key, label, meter) in enumerate((
                ("state", "Battery state", False), ("soc", "State of charge", True), ("pack", "Pack voltage", False),
                ("current", "Current", False), ("spread", "Cell spread", False), ("temp", "Hottest sensor", False))):
            tiles.columnconfigure(column, weight=1, uniform="tile")
            tile = StatTile(tiles, label, meter)
            tile.grid(row=0, column=column, sticky="nsew", padx=(0 if column == 0 else 10, 0))
            self.tiles[key] = tile

        cells = Card(self, "Cell voltages")
        cells.grid(row=1, column=0, sticky="nsew", padx=(0, 10))
        self.sample_age = tk.StringVar()
        self.sample_age_label = tk.Label(cells.header, textvariable=self.sample_age, bg=COLORS["card"],
                                         fg=COLORS["muted"], font=FONT_SMALL, anchor="e")
        self.sample_age_label.pack(side="right")
        self.cell_tiles = []
        for index in range(CELLS):
            row, column = divmod(index, CELL_COLUMNS)
            cells.body.columnconfigure(column, weight=1, uniform="cell")
            tile = CellTile(cells.body, index + 1)
            tile.grid(row=row, column=column, sticky="nsew", padx=(0 if column == 0 else 6, 0), pady=(0 if row == 0 else 6, 0))
            self.cell_tiles.append(tile)
        self.cell_values = [tile.value for tile in self.cell_tiles]
        self.cell_caption = tk.Label(cells.body, text="", bg=COLORS["card"], fg=COLORS["muted"], font=FONT_SMALL, anchor="w")
        self.cell_caption.grid(row=2, column=0, columnspan=CELL_COLUMNS, sticky="ew", pady=(6, 0))

        controls = Card(self, "Controls")
        controls.grid(row=1, column=1, sticky="nsew")
        self.columnconfigure(1, minsize=px(self, 238))  # its texts change; the cells beside it must not move
        self.actions = controls.body  # the app adds the command buttons

        trend = Card(self, "Last 10 minutes")
        trend.grid(row=2, column=0, columnspan=2, sticky="nsew", pady=(10, 0))
        picker = tk.Frame(trend.header, bg=COLORS["card"])
        picker.pack(side="right")
        self.trend = Trend(trend.body, picker)
        self.trend.pack(fill="both", expand=True)

    def _build_details(self, parent) -> None:
        """Second page (the app adds it as a tab): every raw reading behind the overview."""
        page = self.details_page = tk.Frame(parent, bg=COLORS["bg"])
        page.columnconfigure(0, weight=3, uniform="details")
        page.columnconfigure(1, weight=2, uniform="details")
        pack = Card(page, "Pack")
        pack.grid(row=0, column=0, sticky="nsew", padx=(0, 10))
        self.pack_values = KeyValues(
            pack.body,
            [
                "Pack voltage", "Cell delta (AFE)", "Stack voltage", "SOC", "Battery chart",
                "Cycles",
                "Current (CC3)", "CC3 raw", "Partial cycle", "DIO23", "AFE sleep",
                "AFE cycles",
            ],
            multiline=("Cell delta (AFE)", "Battery chart", "AFE sleep"),
            mono=("Pack voltage", "Stack voltage", "SOC", "Cycles", "Current (CC3)", "CC3 raw",
                  "Partial cycle", "AFE cycles"),
        )
        board = Card(page, "Board telemetry")
        board.grid(row=0, column=1, sticky="nsew")
        self.board = KeyValues(
            board.body,
            [
                "Firmware", "MCU uptime", "Notification failures",
                "Usage", "Safety status", "Board clock",
            ],
            multiline=("Usage",),
            mono=("Firmware", "MCU uptime", "Notification failures", "Safety status", "Board clock"),
        )
        clock_row = tk.Frame(board.body, bg=COLORS["card"])
        clock_row.grid(row=len(self.board.values), column=0, columnspan=2, sticky="w", pady=(10, 0))
        self.read_clock_button = button(clock_row, "Read clock", lambda: self.request_clock(False))
        self.read_clock_button.pack(side="left", padx=(0, 6))
        self.sync_clock_button = button(clock_row, "Sync to this PC", lambda: self.request_clock(True))
        self.sync_clock_button.pack(side="left")
        temp = Card(page, "Temperatures")
        temp.grid(row=1, column=0, columnspan=2, sticky="new", pady=(10, 0))
        self.temperature = KeyValues(
            temp.body,
            ["AFE die", "Thermistors"],
            multiline=("Thermistors",),
            mono=("AFE die",),
        )

    def set_connected(self, connected: bool) -> None:
        self.connected = connected
        state = "normal" if connected and self.link is not None else "disabled"
        self.read_clock_button.configure(state=state)
        self.sync_clock_button.configure(state=state)

    def set_pack(self, capacity_mah, build_mode) -> None:
        """The configuration was read: the cycle progress is shown in Ah from now on."""
        set_pack(self.state, capacity_mah, build_mode)

    def reset(self):
        self.state = {}
        self.last_set = None
        self.last_sequence = None
        self.set_count = 0      # complete cell sets received since the connection
        self.bleeding = ()      # numbers of the cells bleeding now
        self.uptime_anchor = None
        self.uptime_seconds_sample = None
        self.published_cells = {}
        self.usage_seconds = None
        self.usage_status = None
        self.stale = False
        for tile in self.cell_tiles:
            tile.value.configure(text="—", fg=self.colors["text"])
            tile.delta.configure(text="")
            tile.meter.set(0)
            tile.mark("")
        self.cell_caption.configure(text="")
        for tile in self.tiles.values():
            tile.set("—")
        self.tiles["soc"].meter.set(0)
        self.trend.reset()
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
                self._show_cells()
        self.trend.refresh()

    def _show_cells(self) -> None:
        """Paint the cell tiles from the last complete set and the latest balancing state."""
        cells = self.state.get("cells", [])[:CELLS]
        if self.last_set is None or len(cells) < CELLS:
            return
        good = [mv for mv in cells if mv]  # the firmware sends 0 for an open wire
        average = sum(good) / len(good) if good else 0
        marked = bool(good) and max(good) - min(good) >= SPREAD_MARK_MV
        asked = p.pack_cells(self.state.get("bal_mask") or 0)
        confirmed = self.state.get("bal_confirmed")  # None: the AFE has not answered yet, or older firmware
        bleeding = asked if confirmed is None else p.pack_cells(confirmed)
        self.bleeding = bleeding
        for index, (tile, mv) in enumerate(zip(self.cell_tiles, cells)):
            color = "muted" if self.stale else "text" if mv else "bad"
            tile.value.configure(text=f"{mv / 1000:.3f} V", fg=self.colors[color])
            tile.meter.set((mv - BAR_LOW_MV) / (BAR_HIGH_MV - BAR_LOW_MV), "faint" if self.stale else "accent")
            away = round(mv - average)
            tile.delta.configure(text="open wire" if not mv else f"{away:+d} mV".replace("-", "−") if away else "0 mV")
            if not mv:
                tile.mark("OPEN", "bad", "chip_active", "bad")
            elif index + 1 in bleeding:
                tile.mark("BLEED", "text", "accent_bg", "accent")
            elif marked and mv == max(good):
                tile.mark("HIGH")
            elif marked and mv == min(good):
                tile.mark("LOW")
            else:
                tile.mark("")
        note = f"Average {average / 1000:.3f} V · bars {BAR_LOW_MV / 1000:.1f} to {BAR_HIGH_MV / 1000:.1f} V"
        if asked and confirmed is None:
            note += " · bleeding requested, not confirmed by the AFE yet"
        elif asked and not confirmed:
            note += " · bleeding requested, but the AFE reports none active"
        elif asked:
            note += " · bleeding confirmed by the AFE"
        self.cell_caption.configure(text=note, fg=self.colors["warn" if asked and confirmed == 0 else "muted"])
        if good:
            spread = max(good) - min(good)
            self.tiles["spread"].set(f"{spread} mV", f"High {cells.index(max(good)) + 1} · low {cells.index(min(good)) + 1}")

    def _show_state(self) -> None:
        """State tile, with the charge switch as its context line."""
        s = self.state
        if "battery_state" not in s:
            return
        if not s["model_ready"]:
            self.tiles["state"].set("Starting", "Awaiting valid samples", "muted")
            return
        name = CHART_STATES.get(s["battery_state"], f"State {s['battery_state']}")
        name = "Confirm" if s["battery_state"] == 5 else name
        cut = str(s.get("dio23", "")).startswith("Low")
        self.tiles["state"].set(name, "" if "dio23" not in s else "Charging cut off" if cut else "Charging allowed",
                                sub_tone="warn" if cut else "muted")

    def _show_current(self) -> None:
        amps = self.state["cc3_ma"] / 1000
        power = amps * self.state.get("stack_mv", 0) / 1000
        self.tiles["current"].set(f"{amps:+.2f} A" if amps else "0.00 A", f"{abs(power):.0f} W")

    def _show_temperature(self, received: float) -> None:
        mask, raw = self.state.get("ntc_mask", 0), self.state.get("ntc_raw", {})
        live = [(dc / 10, name.removesuffix("_deci_c")) for i, (name, dc) in enumerate(raw.items())
                if mask & (1 << i) and -450 < dc < 1400]
        if live:
            hottest, name = max(live)
            self.tiles["temp"].set(f"{hottest:.1f} °C", f"{name} · min {min(live)[0]:.1f} °C")
            self.trend.add("Temperature", hottest, received)
        else:
            self.tiles["temp"].set("—", "No sensor reading")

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
            if self.stale:
                self.stale = False
                self.sample_age_label.configure(fg=self.colors["muted"])
            self.pack_values.set("Pack voltage", f"{s['stack_mv'] / 1000:.2f} V")
            self.pack_values.set("AFE sleep", s["afe_sleep"])
            self.temperature.set("AFE die", f"{s['die_c']:.1f} °C")
            self.last_set = received
            self._show_cells()
            self.tiles["pack"].set(f"{s['stack_mv'] / 1000:.2f} V", f"{s['stack_mv'] / 1000 / CELLS:.3f} V per cell")
            self.trend.add("Pack voltage", s["stack_mv"] / 1000, received)
            used = [mv for mv in s["cells"][:CELLS] if mv]
            if used:
                self.trend.add("Cell spread", max(used) - min(used), received)
            self.last_sequence = raw[1]
            self.published_cells = {f"cell_{i}_mv": mv for i, mv in enumerate(s["cells"][:CELLS], 1)}
            self.set_count += 1
            self.published_cells.update(cell_set_seq=raw[1], pack_mv=s["stack_mv"], die_c=s["die_c"],
                                        battery_status=s["batt"], alarm_status=s["alarm"], afe_sleep=s["afe_sleep"])
            s["cells_complete"] = False  # A repeated status page cannot refresh the display.
            self.refresh()
        elif kind == 0xA6 and raw[2] in (p.CMD_SET_CLOCK, p.CMD_READ_CLOCK) and raw[3] == 0:
            self._show_clock(s["epoch"])
        elif kind == 0xAF:
            self.pack_values.set("Cell delta (AFE)", s["cell_delta"],
                                 "text" if s["cell_delta_valid"] else "warn")
            self.pack_values.set("Stack voltage", s["cell_sum"])
            self._show_cells()
        elif kind == 0xA7:
            self.pack_values.set("AFE cycles", str(s["cycles"]))
            if int.from_bytes(raw[14:16], "little", signed=True) != -32768:  # current in every set (~2 s)
                self.pack_values.set("Current (CC3)", s["current_display"])
                self._show_current()
                self.trend.add("Current", s["cc3_ma"] / 1000, received)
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
            self._show_state()
            self._show_cells()
            self.tiles["soc"].set(f"{s['soc']}%" if s["model_ready"] else "—", "Estimated" if s["model_ready"] else "Awaiting valid samples")
            self.tiles["soc"].meter.set(s["soc"] / 100 if s["model_ready"] else 0)
        elif kind == 0xB3:
            if "current_display" in s:
                self.pack_values.set("Current (CC3)", s["current_display"])
            self.pack_values.set("DIO23", s["dio23"])
            self._show_state()
        elif kind == 0xB4:
            if "current_display" in s:
                self.pack_values.set("Current (CC3)", s["current_display"])
            self.pack_values.set("CC3 raw", s["cc3_raw"])
        elif kind == 0xAA:
            self.temperature.set("Thermistors", s["thermistors"])
            self._show_temperature(received)
        elif kind == 0xB1:
            self.pack_values.set("Partial cycle", s["partial_text"])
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
