"""Ten-minute trend of one live reading, with a hover readout."""
from __future__ import annotations

import math
import time
import tkinter as tk
from collections import deque

from .theme import COLORS, FONT_SMALL, button, px

WINDOW_S = 600.0
GAP_S = 20.0       # a longer silence is a gap, not a line
MAX_POINTS = 6000

# name -> (unit, decimals, smallest vertical span, so noise is not blown up to full height)
SERIES = {
    "Pack voltage": ("V", 2, 0.4),
    "Current": ("A", 2, 1.0),
    "Cell spread": ("mV", 0, 10.0),
    "Temperature": ("°C", 1, 4.0),
}


def nice_ticks(low: float, high: float, count: int = 4) -> list[float]:
    """Round tick values inside low..high."""
    raw = (high - low) / count
    power = 10 ** math.floor(math.log10(raw))
    step = next(m * power for m in (1, 2, 2.5, 5, 10) if m * power >= raw)
    first = math.ceil(low / step - 1e-9)
    return [round((first + i) * step, 6) for i in range(int((high / step) - first + 1e-6) + 1)]


class Trend(tk.Frame):
    def __init__(self, parent, selector_parent):
        super().__init__(parent, bg=COLORS["card"])
        self.points = {name: deque(maxlen=MAX_POINTS) for name in SERIES}
        self.shown = "Pack voltage"
        self.dirty = True
        self.hover = None
        self.buttons = {}
        for name in SERIES:
            made = button(selector_parent, name, lambda n=name: self.select(n))
            made.configure(pady=2)
            made.bind("<Leave>", lambda _e: self._paint_buttons())
            made.pack(side="left", padx=(6, 0))
            self.buttons[name] = made
        self.canvas = tk.Canvas(self, bg=COLORS["card"], highlightthickness=0, height=px(self, 64))
        self.canvas.pack(fill="both", expand=True)
        self.canvas.bind("<Configure>", lambda _e: self.draw())
        self.canvas.bind("<Motion>", lambda e: self._move(e.x))
        self.canvas.bind("<Leave>", lambda _e: self._move(None))
        self._paint_buttons()

    def _paint_buttons(self) -> None:
        for name, made in self.buttons.items():
            on = name == self.shown
            made.configure(bg=COLORS["accent_bg"] if on else COLORS["card"], fg=COLORS["text"] if on else COLORS["muted"])

    def select(self, name: str) -> None:
        self.shown = name
        self._paint_buttons()
        self.draw()

    def add(self, name: str, value: float, at: float) -> None:
        self.points[name].append((at, value))
        self.dirty = True

    def reset(self) -> None:
        for series in self.points.values():
            series.clear()
        self.draw()

    def refresh(self) -> None:
        if self.dirty and self.canvas.winfo_ismapped():
            self.draw()

    def _move(self, x) -> None:
        self.hover = x
        self.draw()

    def draw(self) -> None:
        self.dirty = False
        canvas, c = self.canvas, COLORS
        canvas.delete("all")
        width, height = canvas.winfo_width(), canvas.winfo_height()
        left, right, top, bottom = px(self, 52), width - px(self, 76), px(self, 10), height - px(self, 20)
        if right - left < 40 or bottom - top < 30:
            return
        unit, decimals, span = SERIES[self.shown]
        now = time.monotonic()
        series = self.points[self.shown]
        end = max(now, series[-1][0]) if series else now
        data = [(t, v) for t, v in series if t >= end - WINDOW_S]
        if not data:
            canvas.create_text((left + right) / 2, (top + bottom) / 2, text="Waiting for live data", fill=c["muted"],
                               font=FONT_SMALL)
            return
        low, high = min(v for _, v in data), max(v for _, v in data)
        if high - low < span:
            middle = (high + low) / 2
            low, high = middle - span / 2, middle + span / 2
        pad = (high - low) * 0.12
        low, high = low - pad, high + pad

        def at(t, v):
            return (left + (t - end + WINDOW_S) / WINDOW_S * (right - left),
                    bottom - (v - low) / (high - low) * (bottom - top))

        for tick in nice_ticks(low, high, 3 if bottom - top < px(self, 90) else 4):
            y = at(end, tick)[1]
            canvas.create_line(left, y, right, y, fill=c["edge"])
            canvas.create_text(left - 8, y, text=f"{tick:.{decimals}f}", anchor="e", fill=c["muted"], font=FONT_SMALL)
        for minutes in (10, 8, 6, 4, 2, 0):
            x = at(end - minutes * 60, low)[0]
            canvas.create_text(x, bottom + 4, text=f"−{minutes} min" if minutes else "now", anchor="n", fill=c["muted"],
                               font=FONT_SMALL)
        # One point per pixel is enough; a silence breaks the line.
        run, last_t, last_x = [], None, None
        for t, v in data:
            x, y = at(t, v)
            if last_t is not None and t - last_t > GAP_S:
                self._line(run)
                run = []
            elif last_x is not None and x - last_x < 1 and run:
                last_t = t
                run[-1] = (x, y)
                continue
            run.append((x, y))
            last_t, last_x = t, x
        self._line(run)
        t, v = data[-1]
        if self.hover is not None and left <= self.hover <= right:
            want = end - WINDOW_S + (self.hover - left) / (right - left) * WINDOW_S
            t, v = min(data, key=lambda point: abs(point[0] - want))
            x = at(t, v)[0]
            canvas.create_line(x, top, x, bottom, fill=c["faint"])
        x, y = at(t, v)
        r = px(self, 4)
        canvas.create_oval(x - r, y - r, x + r, y + r, fill=c["accent"], outline=c["card"], width=2)
        label = f"{v:.{decimals}f} {unit}"
        if self.hover is not None and left <= self.hover <= right:
            label += f"\n{max(0, end - t):.0f} s ago"
        canvas.create_text(min(x + r + 6, width - px(self, 70)), min(max(y, top + 8), bottom - 8), text=label, anchor="w",
                           fill=c["text"], font=FONT_SMALL)

    def _line(self, run) -> None:
        if len(run) >= 2:
            self.canvas.create_line(*[n for point in run for n in point], fill=COLORS["accent"], width=2,
                                    joinstyle="round", capstyle="round")
