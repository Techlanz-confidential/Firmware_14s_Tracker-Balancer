"""Faults and recovery dashboard (dark). Run: python -m tools.bms_dashboard  (from the project root)."""
from __future__ import annotations

import queue
import time
import tkinter as tk
from concurrent.futures import Future
from dataclasses import asdict
from datetime import datetime
from pathlib import Path
from tkinter import filedialog, messagebox, ttk
from typing import Callable, Optional

from . import fault_export
from . import features
from . import protocol as p
from .live import CHART_STATES, LivePanel
from .csv_capture import CellLog, CsvCapture
from .config_panel import ConfigPanel
from .protection import ProtectionPanel
from .theme import (COLORS, FONT_CARD, FONT_MONO, FONT_NAV, FONT_SMALL, FONT_TITLE, Card, Chips, KeyValues, apply_theme,
                    button as theme_button, px)
from .calibration_panel import CalibrationPanel
if features.BMS_SW1_TEST_CMD_ENABLED:
    from .test_pages import SocTestPage, Sw1ConfirmBar

STALE_FRAME_S = 5.0
STALE_CYCLES_S = 8.0  # Normally ~1.7 s between HEALTH pages, ~3.7 s across slow pages + retries.
MAX_EVENTS = 300
FREERTOS_HEAP_BYTES = 0x3900  # 14,592 B (configTOTAL_HEAP_SIZE in FreeRTOSConfig.h)


def heap_text(body: p.Memory) -> tuple[str, str]:
    """Format FreeRTOS heap usage and watermark from frame 0xA8."""
    if body.heap_free == 0 and body.heap_min_free == 0 and body.heap_allocs == 0:
        return "not reported", "text"
    total = FREERTOS_HEAP_BYTES
    if body.heap_free <= total and body.heap_min_free <= total:
        used = total - body.heap_free
        peak = total - body.heap_min_free
        text = (f"used {used:,} B (peak {peak:,} B) / {total:,} B\n"
                f"free {body.heap_free:,} B (min {body.heap_min_free:,} B) · "
                f"largest {body.heap_largest_block:,} B · {body.heap_free_blocks} blk · {body.heap_allocs} allocs")
    else:
        text = (f"free {body.heap_free:,} B (min {body.heap_min_free:,} B)\n"
                f"largest {body.heap_largest_block:,} B · {body.heap_free_blocks} blk · {body.heap_allocs} allocs")
    return text, "warn" if body.heap_min_free < 1024 else "text"

def uptime_text(seconds: int) -> str:
    hours, rest = divmod(int(seconds), 3600)
    minutes, secs = divmod(rest, 60)
    return f"{hours}h {minutes:02d}m {secs:02d}s"


def when_text(record: p.LogRecord) -> str:
    if record.epoch:
        return datetime.fromtimestamp(record.epoch).strftime("%Y-%m-%d %H:%M:%S")
    return f"up {uptime_text(record.uptime_s)}"


def cleared_text(record: p.LogRecord, active: bool = False) -> str:
    """When the fault ended and how long it lasted. active: the board reports it now."""
    if record.clear_only:
        return "at that time"  # older firmware: this record is the clear itself
    if not record.clear_epoch:
        return "still active" if active else "not recorded"
    cleared, start = (datetime.fromtimestamp(t) for t in (record.clear_epoch, record.epoch))
    day = "" if cleared.date() == start.date() else "%Y-%m-%d "
    minutes, seconds = divmod(record.lasted_s, 60)
    hours, minutes = divmod(minutes, 60)
    lasted = f"{hours}h {minutes:02d}m" if hours else f"{minutes}m {seconds:02d}s" if minutes else f"{seconds}s"
    return cleared.strftime(day + "%H:%M:%S") + f" · {lasted}"


def state_text(record: p.LogRecord) -> str:
    return "unknown" if record.pack_state is None else CHART_STATES.get(record.pack_state, str(record.pack_state))


def sensor_lines(ntc_dc) -> list[str]:
    sensors = [f"{name} " + ("open" if dc <= p.NTC_OPEN_DC else "short" if dc >= p.NTC_SHORT_DC else f"{dc / 10:.1f}")
               for name, dc in zip(p.NTC_NAMES, ntc_dc)]
    return ["  ".join(sensors[i:i + 3]) + " °C" for i in range(0, len(sensors), 3)]


def fault_text(record: p.LogRecord) -> str:
    """One fault (firmware 0.6.56+): the readings that belong to it, when it started."""
    lines = [f"{p.describe_mask(record.new_faults)}, when it started",
             f"Pack state {state_text(record)}  ·  cycle {record.cycle_count}"]
    if record.fault in p.SNAP_CURRENT:
        lines.append("Current not measured" if record.current_ca is None else f"Current {record.current_ca / 100:+.2f} A")
    elif record.fault in p.SNAP_TEMP:
        lines += sensor_lines(record.ntc_dc) or ["Temperatures not measured"]
    elif record.fault in p.SNAP_AFE:
        lines.append("AFE chip not measured" if record.afe_dc is None else f"AFE chip {record.afe_dc / 10:.1f} °C")
    else:
        cells = [f"{i:>2}: {mv / 1000:.3f} V" for i, mv in enumerate(record.cells, 1)]
        lines += ["  ".join(cells[i:i + 4]) for i in range(0, len(cells), 4)] or ["Cell voltages not measured"]
    return "\n".join(lines)


def detail_text(record: p.LogRecord) -> str:
    """Everything the board measured in the very cycle that showed the fault."""
    if not record.crc_ok:
        return "Damaged record: its checksum does not match."
    if record.fault is not None:
        return fault_text(record)
    if not record.measured:
        return "No AFE reading existed when this fault was logged."
    if not record.full:
        return "Older firmware: this record holds the lowest and highest cell only."
    cells = [f"{i:>2}: {mv / 1000:.3f} V" for i, mv in enumerate(record.cells, 1)]
    lines = [f"Fault {record.seq}, when it started"]
    lines += ["  ".join(cells[i:i + 4]) for i in range(0, len(cells), 4)]
    lines.append(f"Pack {record.stack_10mv / 100:.2f} V  ·  "
                 + ("current not measured" if record.current_ca is None else f"{record.current_ca / 100:+.2f} A")
                 + f"  ·  AFE die {record.die_dc / 10:.1f} °C  ·  cycle {record.cycle_count}")
    lines += sensor_lines(record.ntc_dc)
    if record.clear_epoch and record.clear_max_mv:
        lines.append(f"When it cleared: cells {record.clear_min_mv / 1000:.3f} to {record.clear_max_mv / 1000:.3f} V")
    return "\n".join(lines)


class Dashboard:
    def __init__(self, root: tk.Tk, link, confirm: Callable[[str, str], bool] = messagebox.askyesno,
                 opener: Callable = fault_export.open_file, export_path: Callable = fault_export.default_path):
        self.root = root
        self.opener = opener
        self.export_path = export_path
        self.link = link
        self.confirm = confirm
        self.callbacks: "queue.Queue[tuple[Callable, Future]]" = queue.Queue()
        self.connected = False
        self.session = 0
        self.address = ""
        self.capture = None   # CSV of every notification, and beside it ...
        self.cell_log = None  # ... one row per complete cell set
        self.cells_at = None  # when the first frame of the present cell set came
        self.advertising = None
        self.device_info = None
        self.needs_history = False
        self.scan_rows: dict[str, str] = {}
        self.scan_by_address: dict[str, str] = {}
        self.adv_latest: dict[str, tuple] = {}  # address -> (name, rssi, AdvertSummary | None, received at)
        self._last_scan_ui = 0.0
        self._last_refresh_at = 0.0
        self.last_frame = 0.0
        self.cycles: Optional[int] = None
        self.cycles_changed = 0.0
        self.fault_map: Optional[p.FaultMap] = None
        self.peripheral: Optional[p.Peripheral] = None
        self.status: Optional[p.Status] = None
        self.memory: Optional[p.Memory] = None
        self.log_seq16: Optional[int] = None
        self.log_rows: dict[int, str] = {}
        self.log_records: dict[int, p.LogRecord] = {}  # kept after a disconnect for export
        self.log_summary: Optional[p.LogSummary] = None
        self.log_busy = False
        self.export_pending = False
        self._build()

    # ------------------------------------------------------------------ layout

    def _build(self) -> None:
        root = self.root
        root.title("VouwlBatt BMS dashboard")
        root.configure(bg=COLORS["bg"])
        scale = root.winfo_fpixels("1i") / 96
        width = min(root.winfo_screenwidth() - 40, int(1180 * scale))
        height = min(root.winfo_screenheight() - int(110 * scale), int(860 * scale))  # clear of the taskbar
        root.geometry(f"{width}x{height}+20+10")
        root.minsize(min(width, int(1090 * scale)), min(height, int(660 * scale)))
        apply_theme(root)

        header = tk.Frame(root, bg=COLORS["side"])
        header.pack(fill="x")
        inner = tk.Frame(header, bg=COLORS["side"])
        inner.pack(fill="x", padx=18, pady=(10, 4))
        brand = tk.Frame(inner, bg=COLORS["side"], width=px(root, 160), height=px(root, 30))
        brand.pack_propagate(False)
        brand.pack(side="left")
        tk.Label(brand, text="VouwlBatt BMS", bg=COLORS["side"], fg=COLORS["text"], font=FONT_TITLE).pack(side="left")
        self.pill = tk.Label(inner, text="  Not connected  ", bg=COLORS["chip_off"], fg=COLORS["muted"],
                             font=FONT_SMALL, padx=8, pady=4)
        self.pill.pack(side="right", padx=(10, 0))
        # Two buttons in one place: connecting is the main action, disconnecting is not.
        self.connect_button = theme_button(inner, "Connect", self.toggle_connection, "primary")
        self.connect_button.configure(width=10)
        self.connect_button.pack(side="right", padx=(6, 0))
        self.disconnect_button = theme_button(inner, "Disconnect", self.toggle_connection)
        self.disconnect_button.configure(width=10)
        self._button(inner, "Scan", self.scan).pack(side="right", padx=(10, 0))
        self.device = ttk.Combobox(inner, state="readonly", style="Dark.TCombobox", font=FONT_MONO)
        self.device.pack(side="left", fill="x", expand=True)
        self.device.bind("<<ComboboxSelected>>", lambda _event: self.show_advert())

        # What the selected board advertises, read without connecting (a connection wakes it from Sleep).
        adv = tk.Frame(header, bg=COLORS["side"])
        adv.pack(fill="x", padx=18, pady=(0, 9))
        tk.Label(adv, text="Advertised", bg=COLORS["side"], fg=COLORS["muted"], font=FONT_SMALL, anchor="w").pack(side="left")
        self.adv_state = tk.Label(adv, text="  —  ", bg=COLORS["chip_off"], fg=COLORS["muted"],
                                  font=FONT_SMALL, padx=6, pady=1)
        self.adv_state.pack(side="left", padx=(10, 0))
        self.adv_text = tk.Label(adv, text="Scan to see a board's state and pack summary here without connecting",
                                 bg=COLORS["side"], fg=COLORS["muted"], font=FONT_SMALL, anchor="w", justify="left")
        self.adv_text.pack(side="left", fill="x", expand=True, padx=(10, 0))
        adv.bind("<Configure>", lambda event: self.adv_text.configure(wraplength=max(200, event.width - px(root, 220))))

        self.sw1_bar = None
        if features.BMS_SW1_TEST_CMD_ENABLED:
            self.sw1_bar = Sw1ConfirmBar(root, self.link, self.later, self.note)
            self.sw1_bar.pack(side="bottom", fill="x", padx=18, pady=(0, 6))

        self.sidebar = tk.Frame(root, bg=COLORS["side"], width=px(root, 178))
        self.sidebar.pack_propagate(False)
        self.sidebar.pack(side="left", fill="y")
        self.nav: list[tk.Label] = []

        self.tabs = ttk.Notebook(root, style="Pages.TNotebook")
        self.tabs.pack(fill="both", expand=True, padx=(14, 18), pady=(12, 8))
        self.live = LivePanel(self.tabs, self.link, self.later)
        actions = self.live.actions

        def section(text: str) -> None:
            tk.Label(actions, text=text, bg=COLORS["card"], fg=COLORS["muted"], font=FONT_SMALL,
                     anchor="w").pack(fill="x", pady=(0, 3))

        section("Charging")
        row = tk.Frame(actions, bg=COLORS["card"])
        row.pack(fill="x", pady=(0, 8))
        self.mos_buttons = []
        for level, label in ((0, "Cut off"), (1, "Allow")):
            made = self._button(row, label, lambda value=level: self.set_mos(value))
            made.pack(side="left", fill="x", expand=True, padx=(0 if level == 0 else 6, 0))
            self.mos_buttons.append(made)
        section("Storage")
        self.storage_button = self._button(actions, "Start storage mode", self.toggle_storage)
        self.storage_button.pack(fill="x")
        self.storage_text = tk.Label(actions, text="", bg=COLORS["card"], fg=COLORS["muted"], font=FONT_SMALL,
                                     anchor="nw", justify="left", height=2, wraplength=px(root, 200))
        self.storage_text.pack(fill="x", pady=(2, 2))
        row = tk.Frame(actions, bg=COLORS["card"])
        row.pack(fill="x")
        self.csv_button = self._button(row, "Start CSV", self.toggle_csv)
        self.csv_button.pack(side="left", fill="x", expand=True, padx=(0, 6))
        self.reset_cycles = self._button(row, "Reset cycles", self.arm_cycle_reset)
        self.reset_cycles.pack(side="left", fill="x", expand=True)
        grid = tk.Frame(self.tabs, bg=COLORS["bg"])
        board_page = tk.Frame(self.tabs, bg=COLORS["bg"])
        self.calibration_page = None
        self.soc_test_page = None
        self.fault_inject_page = None
        self.storage_test_page = None
        self.configuration = ConfigPanel(
            self.tabs, self.link, self.later, self.log_event,
            current_ma=lambda: self.live.state.get("cc3_ma"),
            on_loaded=self._on_config_loaded,
        )
        self.protection = ProtectionPanel(self.tabs, self.link, self.later, self.log_event)
        self.faults_page = grid
        for panel, title in ((self.live, "Overview"), (self.live.details_page, "Details"),
                             (grid, "Faults and recovery"), (board_page, "Board and events"),
                             (self.configuration, "Configuration"), (self.protection, "Protection thresholds")):
            self.tabs.add(panel, text=title)
        if features.BMS_SW1_TEST_CMD_ENABLED:
            self.soc_test_page = SocTestPage(self.tabs, self.link, self.later, self.note)
            self.tabs.add(self.soc_test_page, text="SOC Testing")
        self.calibration_page = CalibrationPanel(
            self.tabs,
            self.link,
            self.later,
            current_ma=lambda: self.live.state.get("cc3_ma"),
            on_note=self.note,
            on_saved=lambda: self.configuration.read(False, "Calibration saved. Live record refreshed."),
        )
        self.tabs.add(self.calibration_page, text="Current Calibration")
        self.tabs.bind("<<NotebookTabChanged>>", self._tab_changed)
        for index in range(self.tabs.index("end")):
            item = tk.Label(self.sidebar, text=self.tabs.tab(index, "text"), bg=COLORS["side"], fg=COLORS["muted"],
                            font=FONT_NAV, anchor="w", padx=18, pady=8, cursor="hand2")
            item.pack(fill="x", pady=(10 if index == 0 else 0, 0))
            item.bind("<Button-1>", lambda _e, i=index: self.tabs.select(i))
            item.bind("<Enter>", lambda _e, i=index: self._paint_nav(i))
            item.bind("<Leave>", lambda _e: self._paint_nav())
            self.nav.append(item)
        # The latest event, whatever page is open.
        self.last_note = tk.Label(self.sidebar, text="", bg=COLORS["side"], fg=COLORS["muted"], font=FONT_SMALL,
                                  anchor="sw", justify="left", wraplength=px(root, 148))
        self.last_note.pack(side="bottom", fill="x", padx=18, pady=(0, 12))
        self.fault_pill = tk.Label(self.sidebar, text="", bg=COLORS["side"], fg=COLORS["muted"], font=FONT_SMALL,
                                   anchor="w", padx=8, pady=4)
        self.fault_pill.pack(side="bottom", fill="x", padx=12, pady=(0, 8))
        grid.columnconfigure(0, weight=1, uniform="col")
        grid.columnconfigure(1, weight=1, uniform="col")
        scale = root.winfo_fpixels("1i") / 96
        grid.rowconfigure(1, weight=1, minsize=int(190 * scale))  # the fault log never collapses

        faults = Card(grid, "Faults")
        faults.grid(row=0, column=0, sticky="nsew", padx=(0, 8), pady=(0, 10))
        afe_box = tk.Frame(faults.body, bg=COLORS["card"])
        afe_box.pack(fill="x")
        self.afe_chips = Chips(afe_box, {b: n for b, n in p.FAULT_BITS.items() if b not in p.PERIPHERAL_MAP_BITS})
        tk.Label(faults.body, text="Board", bg=COLORS["card"], fg=COLORS["muted"], font=FONT_SMALL,
                 anchor="w").pack(fill="x", pady=(8, 0))
        board_box = tk.Frame(faults.body, bg=COLORS["card"])
        board_box.pack(fill="x")
        self.board_chips = Chips(board_box, p.PERIPHERAL_BITS, columns=4)
        self.fault_caption = tk.Label(faults.body, text="Red: active now · amber: seen since boot",
                                      bg=COLORS["card"], fg=COLORS["muted"], font=FONT_SMALL, anchor="w")
        self.fault_caption.pack(fill="x", pady=(8, 0))
        self.log_detail = tk.Label(faults.body, text="Select a fault in the log below to see its readings", bg=COLORS["card"],
                                   fg=COLORS["muted"], font=FONT_MONO, anchor="nw", justify="left")
        self.log_detail.pack(fill="both", expand=True, pady=(10, 0))

        recovery = Card(grid, "Recovery")
        recovery.grid(row=0, column=1, sticky="nsew", padx=(8, 0), pady=(0, 10))
        self.recovery = KeyValues(
            recovery.body,
            [
                "Telemetry", "AFE engine", "AFE measuring", "I2C driver reopened", "Failed AFE transactions",
                "Notification failures", "Disconnects", "Stalled-link drops", "MCU uptime", "Reset register",
                "Last self-reset", "Watchdog", "Fault log storage", "Heap (FreeRTOS)",
            ],
            multiline=("AFE engine", "Disconnects", "Stalled-link drops", "Fault log storage", "Heap (FreeRTOS)"),
            mono=("I2C driver reopened", "Failed AFE transactions", "Notification failures", "MCU uptime",
                  "Heap (FreeRTOS)"),
        )

        for column in range(2):
            board_page.columnconfigure(column, weight=1, uniform="board")
        board_page.rowconfigure(1, weight=1)

        reg2 = Card(board_page, "REG2 supply")
        reg2.grid(row=0, column=1, sticky="nsew")
        self.reg2 = KeyValues(
            reg2.body,
            ["Commanded", "Last request", "REG12 Config", "Last byte sent"],
            multiline=("Last request", "REG12 Config"),
            mono=("Last byte sent",),
        )
        buttons = tk.Frame(reg2.body, bg=COLORS["card"])
        buttons.grid(row=4, column=0, columnspan=2, sticky="w", pady=(8, 0))
        self.reg2_on = self._button(buttons, "Switch on", lambda: self.request_reg2(True))
        self.reg2_on.pack(side="left", padx=(0, 6))
        self.reg2_off = self._button(buttons, "Switch off", lambda: self.request_reg2(False))
        self.reg2_off.pack(side="left")
        self.find_button = self._button(buttons, "Find my battery", self.find_battery)
        self.find_button.pack(side="left", padx=(6, 0))
        self.buzzer_on = self._button(buttons, "Buzzer on", lambda: self.set_buzzer(True))
        self.buzzer_on.pack(side="left", padx=(6, 0))
        self.buzzer_off = self._button(buttons, "Buzzer off", lambda: self.set_buzzer(False))
        self.buzzer_off.pack(side="left", padx=(6, 0))

        board = Card(board_page, "Board configuration")
        board.grid(row=0, column=0, sticky="nsew", padx=(0, 10))
        self.board = KeyValues(
            board.body,
            ["Firmware", "AFE", "Settings on the AFE", "Thresholds", "Advertising", "Regulator OTP"],
            multiline=("AFE", "Thresholds", "Advertising", "Regulator OTP"),
        )
        self._button(board.body, "Read configuration", self.read_config).grid(
            row=len(self.board.values), column=0, columnspan=2, sticky="w", pady=(8, 0))

        log = Card(grid, "Fault log")
        log.grid(row=1, column=0, columnspan=2, sticky="nsew")
        bar = tk.Frame(log.body, bg=COLORS["card"])
        bar.pack(fill="x", pady=(0, 6))
        self._button(bar, "Read all", self.read_log_all).pack(side="left", padx=(0, 6))
        self.export_button = self._button(bar, "Export to Excel", self.export_log)
        self.export_button.pack(side="left", padx=(0, 6))
        self.log_caption = tk.Label(bar, text="Connect to read the log", bg=COLORS["card"], fg=COLORS["muted"],
                                    font=FONT_SMALL, anchor="w")
        self.log_caption.pack(side="left", fill="x", expand=True)
        columns = ("seq", "when", "cleared", "new", "active", "state", "cycle", "cells", "current", "ntc")
        self.log_table = ttk.Treeview(log.body, columns=columns, show="headings", height=6, style="Dark.Treeview")
        widths = (45, 135, 135, 170, 110, 80, 50, 90, 80, 90)
        titles = ("#", "Started", "Cleared · lasted", "Faults", "Active then", "Pack state", "Cycle", "Cells mV", "Current A", "Temp °C")
        for column, title, width in zip(columns, titles, widths):
            self.log_table.heading(column, text=title, anchor="w")
            self.log_table.column(column, width=int(width * scale), anchor="w", stretch=column in ("new", "active"))
        scroll = ttk.Scrollbar(log.body, orient="vertical", command=self.log_table.yview)
        self.log_table.configure(yscrollcommand=scroll.set)
        scroll.pack(side="right", fill="y")
        self.log_table.pack(fill="both", expand=True)
        self.log_table.bind("<<TreeviewSelect>>", self._show_log_detail)

        events = Card(board_page, "Events")
        events.grid(row=1, column=0, columnspan=2, sticky="nsew", pady=(10, 0))
        self.events = tk.Text(events.body, height=8, width=10, bg=COLORS["card"], fg=COLORS["text"], font=FONT_MONO,
                              relief="flat", insertbackground=COLORS["text"], wrap="word")
        self.events.pack(fill="both", expand=True)
        self.events.configure(state="disabled")
        self._set_controls()

    @staticmethod
    def _button(parent, text: str, command) -> tk.Button:
        return theme_button(parent, text, command)

    def _paint_nav(self, hover: int = -1) -> None:
        current = self.tabs.index("current")
        for index, item in enumerate(self.nav):
            bg = "accent_bg" if index == current else "raised" if index == hover else "side"
            item.configure(bg=COLORS[bg], fg=COLORS["text" if index in (current, hover) else "muted"])

    def _show_fault_count(self) -> None:
        active = self.fault_map.active if self.fault_map is not None and self.fault_map.cycle else None
        board = self.peripheral.active if self.peripheral is not None else 0
        if not self.connected or active is None:
            text, bg, fg = "", "side", "muted"
        elif active or board:
            count = bin(active).count("1") + bin(board).count("1")
            text, bg, fg = f"⚠ {count} active fault{'s' if count > 1 else ''}", "chip_active", "bad"
        else:
            text, bg, fg = "✓ No active faults", "ok_bg", "ok"
        if self.fault_pill.cget("text") != text:
            self.fault_pill.configure(text=text, bg=COLORS[bg], fg=COLORS[fg])

    def _set_controls(self) -> None:
        state = "normal" if self.connected else "disabled"
        for button in (self.reg2_on, self.reg2_off, self.find_button, self.buzzer_on, self.buzzer_off, self.reset_cycles, *self.mos_buttons,
                       self.storage_button):
            button.configure(state=state)
        if not self.connected:
            self.show_storage()
        show, hide = ((self.disconnect_button, self.connect_button) if self.connected else
                      (self.connect_button, self.disconnect_button))
        if not show.winfo_manager():
            hide.pack_forget()
            show.pack(side="right", padx=(6, 0), after=self.pill)

    # ------------------------------------------------------------------ plumbing

    def later(self, future: Future, handler: Callable[[Future], None]) -> None:
        """Run handler(future) on the Tk thread when the link's future completes."""
        session = self.session
        future.add_done_callback(lambda done: self.callbacks.put((session, handler, done)))

    def pump(self) -> None:
        """Drain queued link events and finished commands; call from Tk every 25 ms."""
        dirty = False
        for _ in range(64):
            try:
                event = self.link.events.get_nowait()
            except queue.Empty:
                break
            self.handle(event)
            dirty = True
        for _ in range(64):
            try:
                session, handler, done = self.callbacks.get_nowait()
            except queue.Empty:
                break
            if session == self.session:
                handler(done)
                dirty = True
        now = time.monotonic()
        if dirty or (now - self._last_refresh_at) >= 0.25:
            self._last_refresh_at = now
            self.refresh()

    def note(self, text: str) -> None:
        self.events.configure(state="normal")
        self.events.insert("1.0", f"{time.strftime('%H:%M:%S')}  {text}\n")
        self.events.delete(f"{MAX_EVENTS}.0", "end")
        self.events.configure(state="disabled")
        self.last_note.configure(text=text)

    # ------------------------------------------------------------------ link events

    def handle(self, event: tuple) -> None:
        kind = event[0]
        if kind == "scan":
            self.add_scan(*event[1:])
        elif kind == "link":
            self.link_changed(event[1], event[2])
        elif kind == "frame":
            self.frame(event[1])
        elif kind == "error":
            self.note(event[1])

    def add_scan(self, address: str, name: str, rssi: int, summary: Optional[p.AdvertSummary]) -> None:
        if self.capture is not None:
            self.log_event("advertisement", dict(name=name, rssi_dbm=rssi, **(asdict(summary) if summary else {})),
                           device=address)
        self.adv_latest[address] = (name, rssi, summary, datetime.now())
        text = f"{name or 'unnamed'}  {address}  {rssi} dBm"
        if summary is not None:
            text = f"{name or 'unnamed'}  [{self.state_name(summary.state)}]  {address}  {rssi} dBm"
            soc = "SOC —" if summary.soc is None else f"SOC {summary.soc}%"
            flag = "  FAULT" if summary.fault else ""
            text += f"  ·  {soc}  {summary.stack_v:.2f} V{flag}"
            if summary.product_id is not None:
                text += f"  ·  {p.PRODUCT_IDS.get(summary.product_id, f'product {summary.product_id}')}"
            if summary.capacity_mah is not None:
                text += f"  ·  {summary.capacity_mah} mAh"
            if summary.build is not None:
                text += f"  ·  {p.BUILD_VARIANTS.get(summary.build, f'build {summary.build}')}"
        known = address in self.scan_by_address
        self.scan_by_address[address] = text
        now = time.monotonic()
        # Refresh scan_rows and the Combobox together so the displayed string is always selectable.
        if (not known) or (not self.device.get()) or ((now - self._last_scan_ui) >= 0.5):
            self._last_scan_ui = now
            selected = self.scan_rows.get(self.device.get())
            self.scan_rows = {label: addr for addr, label in self.scan_by_address.items()}
            self.device.configure(values=sorted(self.scan_rows))
            if not self.device.get():
                self.device.set(text)
            elif selected in self.scan_by_address:
                self.device.set(self.scan_by_address[selected])  # keep the chosen board selected on refresh
        if self.scan_rows.get(self.device.get()) == address:
            self.show_advert()

    @staticmethod
    def state_name(state: int) -> str:
        return "unknown" if state == 15 else CHART_STATES.get(state, f"state {state}")

    def show_advert(self) -> None:
        """The selected board's latest advert: state chip plus every field of the payload."""
        entry = self.adv_latest.get(self.scan_rows.get(self.device.get(), ""))
        if entry is None:
            return
        name, rssi, s, at = entry
        tail = f"{rssi} dBm  ·  last advert {at:%H:%M:%S}"
        if self.connected and self.address and self.scan_rows.get(self.device.get()) == self.address:
            tail += "  (adverts pause while connected; a connection also wakes it from Sleep)"
        if s is None:
            self.adv_state.configure(text="  no BMS data  ", bg=COLORS["chip_off"], fg=COLORS["muted"])
            self.adv_text.configure(text=tail, fg=COLORS["muted"])
            return
        state = self.state_name(s.state)
        if s.fault:
            bg, fg = COLORS["chip_active"], COLORS["bad"]
        elif s.state in (11, 12):  # Sleep, Storage
            bg, fg = COLORS["accent_bg"], COLORS["accent"]
        elif s.state == 0:
            bg, fg = COLORS["ok_bg"], COLORS["ok"]
        elif s.state == 15:
            bg, fg = COLORS["chip_off"], COLORS["muted"]
        else:
            bg, fg = COLORS["chip_latched"], COLORS["warn"]
        self.adv_state.configure(text=f"  {state} ({s.state})" + ("  FAULT  " if s.fault else "  "), bg=bg, fg=fg)
        parts = ["SOC —" if s.soc is None else f"SOC {s.soc}%", f"{s.stack_v:.2f} V"]
        if s.measured:
            parts.append(f"cells {s.min_cell_mv}–{s.max_cell_mv} mV (Δ {s.max_cell_mv - s.min_cell_mv} mV)")
            if s.cold_c is not None or s.hot_c is not None:
                parts.append(f"NTC {'—' if s.cold_c is None else s.cold_c}…{'—' if s.hot_c is None else s.hot_c} °C")
            if s.current_ma is not None:
                parts.append(f"{s.current_ma / 1000:+.2f} A")
        else:
            parts.append("no measurement yet")
        if s.afe_down:
            parts.append("AFE not measuring")
        if s.faults:
            parts.append(f"faults 0x{s.faults:04X}")
        if s.peripheral:
            parts.append(f"peripheral 0x{s.peripheral:02X}")
        if s.reg2_on:
            parts.append("REG2 on")
        if s.product_id is not None:
            parts.append(p.PRODUCT_IDS.get(s.product_id, f"product {s.product_id}"))
        if s.capacity_mah is not None:
            parts.append(f"{s.capacity_mah} mAh")
        if s.build is not None:
            parts.append(p.BUILD_VARIANTS.get(s.build, f"build {s.build}"))
        self.adv_text.configure(text="  ·  ".join(parts) + "  ·  " + tail, fg=COLORS["text"])

    def link_changed(self, text: str, connected: bool) -> None:
        was = self.connected
        self.connected = connected
        if was != connected:
            self.session += 1
            self.log_event("connected" if connected else "disconnected", {"message": text}, device=self.address)
            self.status = self.memory = self.fault_map = self.peripheral = self.advertising = None
            self.device_info = None
            self.cycles = self.log_seq16 = None
            self.log_busy = False
            self.export_pending = False
            self.needs_history = connected
            self.log_rows.clear()
            if connected:  # a new board session: what was read before belongs to the last one
                self.log_records.clear()
                self.log_summary = None
            self.log_table.delete(*self.log_table.get_children())
            for group in (self.board, self.reg2, self.recovery):
                for key in group.values:
                    group.set(key, "—")
            self.log_caption.configure(text="Open Faults and recovery to load history" if connected else "Disconnected")
            self.fault_caption.configure(text="Waiting for the first fault sample")
            self.board_chips.show(0, 0)
            self.afe_chips.show(0, 0)
            self.live.reset()
            self.live.set_connected(connected)
            self.configuration.set_connected(connected)
            self.protection.set_connected(connected)
            for panel in (self.soc_test_page, self.fault_inject_page, self.storage_test_page,
                          self.calibration_page, self.sw1_bar):
                if panel is not None:
                    panel.set_connected(connected)
        self.pill.configure(text=f"  {text}  ", bg=COLORS["chip_off"] if not connected else COLORS["ok_bg"],
                            fg=COLORS["ok"] if connected else COLORS["muted"])
        self.note(text)
        self._set_controls()
        if connected and not was:
            self.last_frame = time.monotonic()
            self.read_config()
            self.live.request_clock(False, set_if_unset=True)  # faults are logged only with a set clock
            self._tab_changed()

    def _tab_changed(self, event=None):
        self._paint_nav()
        if self.connected and self.needs_history and self.tabs.select() == str(self.faults_page):
            self.read_log_all()

    def _on_config_loaded(self, record: dict, status: p.ConfigStatus) -> None:
        self.live.set_pack(record.get("capacityMah"), record.get("buildMode"))
        if self.calibration_page is not None:
            self.calibration_page.on_config_loaded(record, status.shunt_cal_enabled)

    def frame(self, frame: p.Frame) -> None:
        self.last_frame = frame.received_monotonic if frame.received_monotonic is not None else time.monotonic()
        if frame.raw:
            sets = self.live.set_count
            if frame.kind == 0xA1:
                self.cells_at = frame.received_at if frame.received_at is not None else time.time()
            self.live.receive(frame.raw, self.last_frame)
            if self.cell_log is not None and self.live.set_count != sets and self.cells_at is not None:
                try:
                    self.cell_log.write(self.address, self.cells_at, self.live)
                except OSError as exc:
                    self.stop_csv()
                    messagebox.showerror("CSV recording stopped", str(exc), parent=self.root)
            if frame.kind == 0xA9:
                self.show_storage()
            if self.soc_test_page is not None and frame.kind in (0xA9, 0xB1):
                self.soc_test_page.update_state(self.live.state)
            if self.storage_test_page is not None and frame.kind in (0xA9, 0xAF):
                self.storage_test_page.update_state(self.live.state)
            if self.calibration_page is not None and frame.kind in (0xA7, 0xB3, 0xB4):
                self.calibration_page.set_live_current(self.live.state.get("cc3_ma"))
        if len(frame.raw) == p.FRAME_LEN and frame.raw[0] == 0xB2:  # regulator OTP provisioning image
            text = p.otp_text(frame.raw)
            outcome = frame.raw[3]
            tone = "text" if outcome in (2, 8, 9) else ("muted" if outcome in (0, 1) else "bad")
            if self.board.get("Regulator OTP") != text:
                self.note(f"Regulator OTP: {text}")
            self.board.set("Regulator OTP", text, tone)
        body = frame.body
        if isinstance(body, p.FaultMap):
            self.fault_map_frame(body)
        elif isinstance(body, p.Peripheral):
            if self.peripheral is not None and body.active & ~self.peripheral.active:
                self.note("Board fault: " + p.describe_mask(body.active & ~self.peripheral.active, p.PERIPHERAL_BITS))
            self.peripheral = body
            self.board_chips.show(body.active, body.latched)
        elif isinstance(body, p.Status):
            if self.status is not None and body.bus_recoveries > self.status.bus_recoveries:
                self.note(f"I2C driver reopened (total {body.bus_recoveries})")
            self.status = body
        elif isinstance(body, p.Health):
            if self.cycles != body.cycles:
                self.cycles, self.cycles_changed = body.cycles, time.monotonic()
            self.recovery.set("Notification failures", str(body.notify_failures),
                              "warn" if body.notify_failures else "text")
        elif isinstance(body, p.Memory):
            if self.memory is not None and body.disconnects > self.memory.disconnects:
                self.note(f"Board saw a disconnect: {p.disconnect_text(body.last_reason)}")
            self.memory = body
            last = f", last {p.disconnect_text(body.last_reason)}" if body.disconnects else ""
            self.recovery.set("Disconnects", f"{body.disconnects} since boot{last}")
            self.recovery.set("Reset register", f"{p.reset_register_text(body.reset_reason)}"
                              f" (0x{body.reset_reason:08X})",
                              "warn" if (body.reset_reason & 0xF7) == 0x36 else "text")  # watchdog
            self.recovery.set("Heap (FreeRTOS)", *heap_text(body))
        elif isinstance(body, p.AdvertisingStats):
            self.advertising = body
            tone = "warn" if body.refused else "text"
            self.board.set("Advertising", f"{body.published} updates, {body.refused} refused"
                           f" (last status 0x{body.last_status:02X}), {body.reenabled} restarts", tone)
            if body.link_drops == 0:
                self.recovery.set("Stalled-link drops", "none since boot")
            else:
                self.recovery.set("Stalled-link drops", f"{body.link_drops} since boot, last request status "
                                  f"0x{body.last_drop_status:02X}", "warn")
            if body.self_reset is not None:
                self.recovery.set("Last self-reset", p.self_reset_text(*body.self_reset),
                                  "warn" if body.self_reset[0] else "text")
                self.recovery.set("Watchdog", "armed (20 s)" if body.watchdog else "NOT armed",
                                  "text" if body.watchdog else "bad")
                if self.calibration_page is not None:
                    self.calibration_page.set_board_capabilities(body.current_cal_enabled)
                for panel in (self.soc_test_page, self.sw1_bar):
                    if panel is not None:
                        panel.set_firmware_enabled(body.gui_test_enabled)

        if self.capture is not None:
            self.log_event("notification", frame=frame)

    def fault_map_frame(self, body: p.FaultMap) -> None:
        old = self.fault_map
        if old is not None:
            board = sum(1 << bit for bit in p.PERIPHERAL_MAP_BITS)  # noted from the peripheral byte
            rose = body.active & ~old.active & ~board
            cleared = old.active & ~body.active & ~board
            if rose:
                self.note("Fault active: " + p.describe_mask(rose))
            if cleared:
                self.note("Fault cleared: " + p.describe_mask(cleared))
            if body.reg2_outcome != old.reg2_outcome:
                self.note("REG2: " + p.REG2_OUTCOMES.get(body.reg2_outcome, str(body.reg2_outcome)))
        self.fault_map = body
        self.afe_chips.show(body.active, body.latched)
        caption = ("Waiting for the first fault sample" if body.cycle == 0
                   else f"Sample {body.cycle} · red: active now · amber: seen since boot")
        if self.fault_caption.cget("text") != caption:
            self.fault_caption.configure(text=caption)
        outcome = p.REG2_OUTCOMES.get(body.reg2_outcome, str(body.reg2_outcome))
        refused = body.reg2_outcome >= 4 and body.reg2_outcome != 9
        self.reg2.set("Commanded", p.REG2_LIVE.get(body.reg2_live, str(body.reg2_live)),
                      "warn" if body.reg2_live == 3 else "text")
        self.reg2.set("Last request", outcome, "bad" if refused else "text")
        self.reg2.set("REG12 Config", self.reg12_text(body.reg12_config))
        self.reg2.set("Last byte sent", "none since boot" if body.reg12_sent == 0 else f"0x{body.reg12_sent:02X}")
        if self.log_seq16 is None:
            self.log_seq16 = body.log_seq16
        elif body.log_seq16 != self.log_seq16 and not self.log_busy:  # busy: looked at again with the next frame
            new = (body.log_seq16 - self.log_seq16) & 0xFFFF  # faults that come together have a record each
            self.log_seq16 = body.log_seq16
            self.read_log_newest(min(new, 20))

    @staticmethod
    def reg12_text(value: int) -> str:
        volts = {0: "1.8", 1: "1.8", 2: "1.8", 3: "1.8", 4: "2.5", 5: "3.0", 6: "3.3", 7: "5.0"}
        reg1 = f"REG1 {'on' if value & 1 else 'off'} {volts[(value >> 1) & 7]} V"
        reg2 = f"REG2 {'on' if value & 0x10 else 'off'} {volts[(value >> 5) & 7]} V"
        return f"0x{value:02X} · {reg1} · {reg2} (power-up)"

    # ------------------------------------------------------------------ periodic view

    def refresh(self) -> None:
        self.live.refresh()
        self._show_fault_count()
        seconds, stale_time = self.live.uptime()
        if seconds is not None:
            text = uptime_text(seconds) + (" · stale" if stale_time else "")
            if self.recovery.get("MCU uptime") != text:
                self.recovery.set("MCU uptime", text, "warn" if stale_time else "text")
        now = time.monotonic()
        if not self.connected:
            self.recovery.set("Telemetry", "not connected", "muted")
        elif now - self.last_frame > STALE_FRAME_S:
            self.recovery.set("Telemetry", f"no frame for {now - self.last_frame:.0f} s", "bad")
        else:
            self.recovery.set("Telemetry", "live", "ok")
        if self.status is not None:
            state = p.AFE_STATES.get(self.status.afe_state, str(self.status.afe_state))
            error = p.AFE_ERRORS.get(self.status.last_error, str(self.status.last_error))
            tone = "ok" if self.status.afe_state == 4 and self.status.last_error == 0 else "warn"
            self.recovery.set("AFE engine", f"{state} · last error: {error}", tone)
            self.recovery.set("I2C driver reopened", str(self.status.bus_recoveries),
                              "warn" if self.status.bus_recoveries else "text")
            self.recovery.set("Failed AFE transactions", str(self.status.failed_reads),
                              "warn" if self.status.failed_reads else "text")
        if self.cycles is not None and self.connected:
            stalled = now - self.cycles_changed > STALE_CYCLES_S
            self.recovery.set("AFE measuring", f"stalled at cycle {self.cycles}" if stalled
                              else f"advancing (cycle {self.cycles})", "bad" if stalled else "ok")

    # ------------------------------------------------------------------ actions

    def log_event(self, event, details=None, *, frame=None, device=None):
        if self.capture is None:
            return
        values = {} if device is not None else self.capture.snapshot(
            self.live, (self.status, self.memory, self.peripheral, self.fault_map, self.advertising))
        try:
            self.capture.write(self.address if device is None else device, event, values, details, frame)
        except OSError as exc:
            self.stop_csv()
            messagebox.showerror("CSV recording stopped", str(exc), parent=self.root)

    def stop_csv(self):
        if self.capture is not None:
            files = [self.capture.file] + ([self.cell_log.file] if self.cell_log is not None else [])
            self.capture = self.cell_log = None
            self.csv_button.configure(text="Start CSV")
            try:
                for file in files:
                    file.close()
            except OSError as exc:
                messagebox.showerror("Closing CSV", str(exc), parent=self.root)

    def toggle_csv(self):
        if self.capture is not None:
            self.stop_csv()
            return
        path = filedialog.asksaveasfilename(parent=self.root, title="Record dashboard telemetry",
                                            initialfile=datetime.now().strftime("bms-%Y%m%d-%H%M%S.csv"),
                                            defaultextension=".csv", filetypes=[("CSV", "*.csv")])
        if not path:
            return
        cells_path = Path(path).with_name(Path(path).stem + "-cells.csv")
        files = []
        try:
            files = [open(path, "w", encoding="utf-8-sig", newline="")]
            files.append(open(cells_path, "w", encoding="utf-8-sig", newline=""))
            self.capture, self.cell_log = CsvCapture(files[0]), CellLog(files[1])
        except OSError as exc:
            self.capture = self.cell_log = None
            for file in files:
                file.close()
            messagebox.showerror("Opening CSV", str(exc), parent=self.root)
            return
        self.csv_button.configure(text="Stop CSV")
        self.note(f"Recording cells to {cells_path.name}, everything to {Path(path).name}")
        self.log_event("recording_started", {"connected": self.connected})
        if self.device_info is not None:
            self.log_event("device_info", asdict(self.device_info))
        if self.configuration.record:
            self.log_event("staged_configuration" if self.configuration.staged_view else "live_configuration",
                           self.configuration.record)
        if self.protection.values:
            self.log_event("thresholds", self.protection.values)

    def scan(self) -> None:
        self.note("Scanning for boards advertising 0xFFF0")
        self.link.start_scan()

    def toggle_connection(self) -> None:
        if self.connected:
            self.link.disconnect()
            return
        address = self.scan_rows.get(self.device.get())
        if address is None:
            self.note("Pick a board from the list (Scan first)")
            return
        self.address = address
        self.link.connect(address)

    def set_mos(self, level):
        def completed(done):
            try:
                ack = done.result()
                if ack.ok:
                    self.note("Charge request accepted" if level else "Charge cutoff requested")
                else:
                    self.note(f"DIO23 refused: {p.ACK_RESULTS.get(ack.result, ack.result)}")
            except Exception as exc:
                self.note(f"DIO23 command failed: {exc}")
        self.later(self.link.send(p.command(0x1B, level)), completed)

    def in_storage(self) -> bool:
        return self.connected and self.live.state.get("battery_state") == p.CHART_STORAGE

    def toggle_storage(self):
        """One press starts Storage (bleed every cell down to the storage voltage); in Storage it stops it."""
        start = not self.in_storage()

        def completed(done):
            try:
                refused, target = p.storage_answer(done.result())
                if refused:
                    self.note(f"Storage mode refused: {refused}")
                elif start:
                    self.note(f"Storage mode started: cells drain to {target / 1000:.2f} V. It continues after you disconnect.")
                else:
                    self.note("Storage mode stopped")
            except Exception as exc:
                self.note(f"Storage command failed: {exc}")
        self.later(self.link.send(p.storage_command(start)), completed)

    def show_storage(self) -> None:
        active = self.in_storage()
        self.storage_button.configure(text="Stop storage mode" if active else "Start storage mode")
        text = ""
        if active:
            cells = p.pack_cells(self.live.state.get("bal_mask", 0))
            text = f"Target {self.live.state.get('storage_target_mv', 0) / 1000:.2f} V · " + (
                "bleeding cells " + ", ".join(map(str, cells)) if cells else "paused (temperature or protection)")
        self.storage_text.configure(text=text)

    def arm_cycle_reset(self):
        def armed(done):
            try:
                if not done.result().ok:
                    self.note("Cycle reset unavailable")
                    return
                if self.confirm("Reset whole cycle count",
                                "Press and hold SW1 now for 3 seconds. While holding it, confirm within "
                                "12 seconds to reset the stored whole cycle count to zero."):
                    self.later(self.link.send(bytes((0x1C,)) + b"RST"), committed)
            except Exception as exc:
                self.note(f"Cycle reset failed: {exc}")

        def committed(done):
            try:
                ack = done.result()
                self.note("Cycle count reset to zero" if ack.ok else
                          f"Cycle reset refused: {p.ACK_RESULTS.get(ack.result, ack.result)}")
            except Exception as exc:
                self.note(f"Cycle reset failed: {exc}")

        self.later(self.link.send(bytes((0x1C,)) + b"ARM"), armed)

    def request_reg2(self, on: bool) -> None:
        verb = "on" if on else "off"
        question = (f"Switch REG2 {verb}?\n\nThe board sends REG12_CONTROL only after checking the AFE: "
                    "unsealed, not in CONFIG_UPDATE, REG1 on at 3.3 V and REG2 never at another voltage. "
                    "It is not retried and an AFE reset returns REG2 to its power-up setting.")
        if not self.confirm("REG2 supply", question):
            return
        self.note(f"REG2 {verb} requested")
        self.later(self.link.send(p.reg2_command(on)), self._reg2_done)

    def find_battery(self) -> None:
        """0x1D 01: the board switches REG2 on and sounds the buzzer for 10 s (no confirmation needed)."""
        self.note("Find my battery requested")

        def done(result: Future) -> None:
            try:
                ack = result.result()
            except Exception as exc:
                self.note(f"Find my battery not delivered: {exc}")
                return
            self.note("Find my battery: REG2 on and buzzer for 10 s" if ack.ok
                      else f"Find my battery refused: {p.ACK_RESULTS.get(ack.result, ack.result)}")

        self.later(self.link.send(p.find_command(True)), done)

    def set_buzzer(self, on: bool) -> None:
        """0x24: the whole buzzer, find my battery too. It is on again after a restart of the board."""
        word = "on" if on else "off"

        def done(result: Future) -> None:
            try:
                ack = result.result()
            except Exception as exc:
                self.note(f"Buzzer {word} not delivered: {exc}")
                return
            self.note(f"Buzzer switched {word}" if ack.ok
                      else f"Buzzer {word} refused: {p.ACK_RESULTS.get(ack.result, ack.result)}")

        self.later(self.link.send(p.buzzer_command(on)), done)

    def _reg2_done(self, done: Future) -> None:
        try:
            ack = done.result()
        except Exception as exc:
            self.note(f"REG2 request not delivered: {exc}")
            return
        self.note("REG2 request queued on the board" if ack.ok
                  else f"REG2 request refused: {p.ACK_RESULTS.get(ack.result, ack.result)}")

    def read_config(self) -> None:
        self.later(self.link.send(p.info_command()), self._config_done)

    def _config_done(self, done: Future) -> None:
        try:
            info = p.device_info(done.result())
        except Exception as exc:
            self.note(f"Configuration read failed: {exc}")
            return
        fw_text = f"{info.firmware} · protocol {info.protocol}"
        fw_tone = "text" if info.protocol == p.PROTOCOL else "warn"
        self.board.set("Firmware", fw_text, fw_tone)
        self.live.board.set("Firmware", fw_text, fw_tone)
        self.log_event("device_info", asdict(info))
        self.device_info = info
        number = "not read yet" if info.device_number == 0 else f"BQ{info.device_number:04X}"
        self.board.set("AFE", f"{number} · {info.cells} cells (map 0x{info.cell_map:04X}) · "
                       f"{p.AFE_STATES.get(info.afe_state, info.afe_state)}")
        applied = "applied" if info.config_flags & 1 else "NOT applied"
        verified = "verified" if info.config_flags & 2 else "NOT verified"
        self.board.set("Settings on the AFE", f"{applied}, {verified}", "ok" if info.config_flags == 3 else "bad")
        match = info.applied_crc == info.stored_crc
        self.board.set("Thresholds", f"from {p.THRESHOLD_SOURCES.get(info.source, info.source)} · CRC "
                       f"0x{info.stored_crc:04X} {'matches the AFE' if match else 'differs from the AFE'}",
                       "text" if match else "warn")

    def read_log_all(self) -> None:
        if self.log_busy:
            return
        self.needs_history = False
        self.log_busy = True
        self.later(self.link.send(p.log_command(p.LOG_SUMMARY_ONLY)), self._summary_done)

    def _summary_done(self, done: Future) -> None:
        try:
            summary = p.log_summary(done.result())
        except Exception as exc:
            self.log_busy = False
            self._export_stopped(exc)
            self.note(f"Fault log summary failed: {exc}")
            return
        self.show_summary(summary)
        count = min(summary.stored, summary.newest_seq, summary.depth or p.LOG_DEPTH, p.LOG_AGE_MAX + 1)
        self._read_ages(list(range(count)))

    def show_summary(self, summary: p.LogSummary) -> None:
        self.log_summary = summary
        if self.fault_inject_page is not None:
            self.fault_inject_page.update_summary(summary)
        self.log_event("fault_log_summary", asdict(summary))
        tone = "text" if summary.status == 0 and summary.write_failures == 0 else "warn"
        self.recovery.set("Fault log storage", f"{summary.stored}/{summary.depth} records · "
                          f"{summary.status_text()} · {summary.write_failures} write failures", tone)
        pending = f" · waiting: {p.describe_mask(summary.pending)}" if summary.pending else ""
        if summary.waiting_for_clock:
            pending += " (until the board clock is set)"
        self.log_caption.configure(text=f"{summary.newest_seq} records written ever · "
                                        f"{summary.tokens} writes available now{pending}")

    def read_log_newest(self, count: int = 1) -> None:
        self.log_busy = True
        self._read_ages(list(range(count)))

    def _read_ages(self, ages: list[int]) -> None:
        if not ages:
            self.log_busy = False
            if self.export_pending:
                self.export_pending = False
                self._export_now()
            return
        age = ages[0]
        self.later(self.link.read_log(age), lambda done: self._record_done(done, ages[1:]))

    def _record_done(self, done: Future, remaining: list[int]) -> None:
        try:
            ack, record = done.result()
        except Exception as exc:
            self.log_busy = False
            self._export_stopped(exc)
            self.note(f"Fault log read stopped: {exc}")
            return
        self.show_summary(p.log_summary(ack))
        if record is not None:
            self.add_record(record)
        self._read_ages(remaining)

    def _show_log_detail(self, _event=None) -> None:
        chosen = self.log_table.selection()
        record = self.log_records.get(int(self.log_table.item(chosen[0], "values")[0])) if chosen else None
        if record is not None:
            self.log_detail.configure(text=detail_text(record), fg=COLORS["text"])

    def add_record(self, record: p.LogRecord) -> None:
        self.log_records[record.seq] = record
        self.log_event("fault_log_record", asdict(record))
        cells = f"{record.min_cell_mv}–{record.max_cell_mv}" if record.measured or record.cells else "—"
        current = "—" if record.current_ca is None else f"{record.current_ca / 100:+.2f}"
        ntc = (f"{record.afe_dc / 10:.1f}" if record.afe_dc is not None else
               f"{record.min_ntc_dc / 10:.1f}–{record.max_ntc_dc / 10:.1f}"
               if record.min_ntc_dc or record.max_ntc_dc else "—")
        newest = max(r.seq for r in self.log_records.values() if record.fault is None or r.fault == record.fault)
        active = self.fault_map is not None and bool(record.new_faults & self.fault_map.active) and \
            record.seq == newest
        values = (record.seq, when_text(record), cleared_text(record, active), p.describe_mask(record.new_faults),
                  p.describe_mask(record.active_faults) if record.fault is None else "",
                  state_text(record) if record.fault is not None else "—", record.cycle_count or "", cells, current, ntc)
        if not record.crc_ok:
            values = (record.seq, "damaged record",) + ("",) * 8
        if record.seq in self.log_rows:
            self.log_table.item(self.log_rows[record.seq], values=values)
            return
        # Newest first.
        position = 0
        for index, item in enumerate(self.log_table.get_children()):
            if int(self.log_table.item(item, "values")[0]) < record.seq:
                position = index
                break
            position = index + 1
        self.log_rows[record.seq] = self.log_table.insert("", position, values=values)

    # ------------------------------------------------------------------ Excel export

    def export_log(self) -> None:
        """Read the whole log from the board (when connected), then write and open a workbook."""
        if self.connected:
            if self.log_busy or self.export_pending:
                self.note("The fault log is being read; press Export again in a moment")
                return
            self.export_pending = True
            self.read_log_all()
            return
        self._export_now()

    def _export_stopped(self, exc: Exception) -> None:
        if self.export_pending:
            self.export_pending = False
            self.note(f"Excel export stopped: {exc}")

    def _export_now(self) -> None:
        if not self.log_records:
            self.note("No fault records to export" if self.connected else "Connect to a board to export its fault log")
            return
        device = self.device.get().split("  ")[0] if self.device.get() else self.address
        try:
            path = fault_export.export_fault_log(self.log_records.values(), self.export_path(device),
                                                 self.log_summary, self.device_info, device)
        except ImportError:
            self.note("Excel export needs openpyxl: python -m pip install openpyxl")
            return
        except OSError as exc:
            self.note(f"Excel export failed: {exc}")
            return
        self.note(f"Fault log exported ({len(self.log_records)} records): {path}")
        try:
            self.opener(path)
        except OSError as exc:
            self.note(f"Could not open {path.name}: {exc}")


def dpi_aware() -> None:
    """Sharp text on scaled Windows displays (Tk then scales itself)."""
    try:
        import ctypes
        ctypes.windll.shcore.SetProcessDpiAwareness(1)
    except (AttributeError, OSError):
        pass


def main() -> None:
    from .link import BmsLink

    dpi_aware()
    root = tk.Tk()
    link = BmsLink()
    dashboard = Dashboard(root, link)

    def tick() -> None:
        dashboard.pump()
        root.after(25, tick)

    def close() -> None:
        dashboard.stop_csv()
        link.close()
        root.destroy()

    root.protocol("WM_DELETE_WINDOW", close)
    root.after(25, tick)
    link.start_scan()
    root.mainloop()
