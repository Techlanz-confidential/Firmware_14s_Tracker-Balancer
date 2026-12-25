"""Colours, fonts, ttk styles and the small widgets every dashboard page shares."""
from __future__ import annotations

import tkinter as tk
from tkinter import font as tkfont, ttk

COLORS = {
    "bg": "#0f1216", "side": "#0b0e12", "card": "#171b21", "raised": "#212832", "hover": "#2b3440",
    "edge": "#262d37", "text": "#e8ebef", "muted": "#8d97a5", "faint": "#5d6775",
    "accent": "#3d8bfd", "accent_bg": "#16304f",
    "ok": "#2fb170", "ok_bg": "#12301f", "warn": "#e0a030", "bad": "#ef5350",
    "chip_off": "#212832", "chip_latched": "#3a2d10", "chip_active": "#4a1b1d",
}
FONT = ("Segoe UI", 10)
FONT_SMALL = ("Segoe UI", 9)
FONT_TINY = ("Segoe UI Semibold", 8)
FONT_NAV = ("Segoe UI", 10)
FONT_TITLE = ("Segoe UI Semibold", 14)
FONT_CARD = ("Segoe UI Semibold", 10)
FONT_VALUE = ("Segoe UI Semibold", 17)
FONT_CELL = ("Segoe UI Semibold", 12)
FONT_MONO = ("Consolas", 9)
FONT_MONO_VALUE = ("Consolas", 10)


def px(widget, size: float) -> int:
    """A size in 96-dpi pixels, scaled to this display."""
    return round(size * widget.winfo_fpixels("1i") / 96)


def apply_theme(root: tk.Misc) -> None:
    """Dark ttk styles for every page. Safe to call more than once."""
    c = COLORS
    style = ttk.Style(root)
    style.theme_use("clam")
    style.configure(".", background=c["bg"], foreground=c["text"], font=FONT, bordercolor=c["edge"],
                    lightcolor=c["edge"], darkcolor=c["edge"], troughcolor=c["bg"], focuscolor=c["accent"])
    style.configure("TFrame", background=c["bg"])
    style.configure("TLabel", background=c["bg"], foreground=c["text"])
    style.configure("Muted.TLabel", foreground=c["muted"], font=FONT_SMALL)
    style.configure("TLabelframe", background=c["bg"], bordercolor=c["edge"], relief="solid", borderwidth=1)
    style.configure("TLabelframe.Label", background=c["bg"], foreground=c["muted"], font=FONT_CARD)
    style.configure("TButton", background=c["raised"], foreground=c["text"], bordercolor=c["raised"],
                    lightcolor=c["raised"], darkcolor=c["raised"], relief="flat", padding=(12, 5), font=FONT_SMALL)
    style.map("TButton", background=[("disabled", c["card"]), ("active", c["hover"])],
              foreground=[("disabled", c["faint"])],
              **{k: [("disabled", c["card"]), ("active", c["hover"])] for k in ("bordercolor", "lightcolor", "darkcolor")})
    style.configure("TEntry", fieldbackground=c["raised"], foreground=c["text"], insertcolor=c["text"], padding=4,
                    bordercolor=c["edge"], lightcolor=c["raised"], darkcolor=c["raised"])
    style.map("TEntry", fieldbackground=[("disabled", c["card"])], foreground=[("disabled", c["faint"])],
              bordercolor=[("focus", c["accent"])])
    style.configure("TScrollbar", background=c["raised"], troughcolor=c["bg"], bordercolor=c["bg"],
                    lightcolor=c["raised"], darkcolor=c["raised"], arrowcolor=c["muted"], relief="flat")
    style.map("TScrollbar", background=[("disabled", c["bg"]), ("active", c["hover"])],
              arrowcolor=[("disabled", c["bg"])], lightcolor=[("disabled", c["bg"])], darkcolor=[("disabled", c["bg"])])
    style.configure("Dark.TCombobox", fieldbackground=c["raised"], background=c["raised"], foreground=c["text"],
                    arrowcolor=c["muted"], bordercolor=c["edge"], lightcolor=c["raised"], darkcolor=c["raised"], padding=5)
    style.map("Dark.TCombobox", fieldbackground=[("readonly", c["raised"])], foreground=[("readonly", c["text"])],
              selectbackground=[("readonly", c["raised"])], selectforeground=[("readonly", c["text"])])
    root.option_add("*TCombobox*Listbox.background", c["card"])
    root.option_add("*TCombobox*Listbox.foreground", c["text"])
    root.option_add("*TCombobox*Listbox.selectBackground", c["accent_bg"])
    root.option_add("*TCombobox*Listbox.font", FONT_SMALL)
    style.configure("Dark.Treeview", background=c["card"], fieldbackground=c["card"], foreground=c["text"],
                    rowheight=px(root, 25), font=FONT_SMALL, borderwidth=0, bordercolor=c["edge"],
                    lightcolor=c["card"], darkcolor=c["card"])
    style.configure("Dark.Treeview.Heading", background=c["raised"], foreground=c["muted"], font=FONT_SMALL,
                    relief="flat", padding=(6, 5))
    style.map("Dark.Treeview.Heading", background=[("active", c["hover"])])
    style.map("Dark.Treeview", background=[("selected", c["accent_bg"])], foreground=[("selected", c["text"])])
    # The sidebar replaces the notebook's own tab strip.
    style.layout("Pages.TNotebook.Tab", [])
    style.configure("Pages.TNotebook", background=c["bg"], borderwidth=0, bordercolor=c["bg"], lightcolor=c["bg"],
                    darkcolor=c["bg"], tabmargins=0, padding=0)


def button(parent, text: str, command, kind: str = "normal") -> tk.Button:
    """Flat button with a hover state. kind: normal, primary or danger."""
    base, over = {"primary": (COLORS["accent"], "#5a9dff"), "danger": (COLORS["chip_active"], "#66262a")}.get(
        kind, (COLORS["raised"], COLORS["hover"]))
    made = tk.Button(parent, text=text, command=command, bg=base, fg="#ffffff" if kind == "primary" else COLORS["text"],
                     activebackground=over, activeforeground=COLORS["text"], relief="flat", bd=0, font=FONT_SMALL,
                     padx=12, pady=5, cursor="hand2", disabledforeground=COLORS["faint"])
    made.bind("<Enter>", lambda _e: made.configure(bg=over) if str(made["state"]) == "normal" else None)
    made.bind("<Leave>", lambda _e: made.configure(bg=base if str(made["state"]) == "normal" else COLORS["raised"]))
    return made


class Card(tk.Frame):
    def __init__(self, parent, title: str):
        super().__init__(parent, bg=COLORS["card"], highlightbackground=COLORS["edge"], highlightthickness=1)
        self.header = tk.Frame(self, bg=COLORS["card"])
        self.header.pack(fill="x", padx=14, pady=(10, 6))
        tk.Label(self.header, text=title, bg=COLORS["card"], fg=COLORS["text"], font=FONT_CARD,
                 anchor="w").pack(side="left")
        self.body = tk.Frame(self, bg=COLORS["card"])
        self.body.pack(fill="both", expand=True, padx=14, pady=(0, 12))


class KeyValues:
    """Two-column label grid with pinned column widths so live updates never jiggle."""

    def __init__(self, parent, keys: list[str], multiline: tuple[str, ...] = (), mono: tuple[str, ...] = ()):
        self.values: dict[str, tk.Label] = {}
        self.keys: list[tk.Label] = []
        self._cache: dict[str, tuple[str, str]] = {}
        self._last_wrap = 0
        key_font = tkfont.Font(root=parent.winfo_toplevel(), font=FONT_SMALL)
        self._key_width = max((key_font.measure(key) for key in keys), default=80) + 18
        multiline_set = set(multiline)
        mono_set = set(mono)
        for row, key in enumerate(keys):
            label = tk.Label(parent, text=key, bg=COLORS["card"], fg=COLORS["muted"], font=FONT_SMALL, anchor="nw")
            label.grid(row=row, column=0, sticky="nw", padx=(0, 14), pady=1)
            value = tk.Label(
                parent, text="—", bg=COLORS["card"], fg=COLORS["text"],
                font=FONT_MONO_VALUE if key in mono_set else FONT,
                anchor="nw", justify="left",
                height=2 if key in multiline_set else 1,
            )
            value.grid(row=row, column=1, sticky="new", pady=1)
            self.keys.append(label)
            self.values[key] = value
        parent.columnconfigure(0, minsize=self._key_width)
        parent.columnconfigure(1, weight=1, minsize=180)
        parent.bind("<Configure>", self._wrap, add="+")

    def _wrap(self, event) -> None:
        """Wrap values to the card's current width with hysteresis to avoid feedback jitter."""
        if event.width < 120:
            return
        wrap = max(140, event.width - self._key_width - 8)
        if abs(wrap - self._last_wrap) < 4:
            return
        self._last_wrap = wrap
        for value in self.values.values():
            value.configure(wraplength=wrap)

    def set(self, key: str, text: str, tone: str = "text") -> None:
        if self._cache.get(key) == (text, tone):
            return
        self._cache[key] = (text, tone)
        self.values[key].configure(text=text, fg=COLORS[tone])

    def get(self, key: str) -> str:
        return self.values[key].cget("text")


class Chips:
    """One chip per fault: red while active, amber when seen since boot, dark when clear."""

    def __init__(self, parent, bits: dict[int, str], columns: int = 3):
        self.chips: dict[int, tk.Label] = {}
        self._cache: dict[int, tuple[int, int]] = {}
        for index, (bit, name) in enumerate(sorted(bits.items())):
            chip = tk.Label(parent, text=name, bg=COLORS["chip_off"], fg=COLORS["muted"], font=FONT_SMALL,
                            padx=8, pady=4, anchor="w")
            chip.grid(row=index // columns, column=index % columns, sticky="ew", padx=3, pady=3)
            self.chips[bit] = chip
        for column in range(columns):
            parent.columnconfigure(column, weight=1, uniform="chip")

    def show(self, active: int, latched: int) -> None:
        for bit, chip in self.chips.items():
            state = (1 if (active & (1 << bit)) else 0, 1 if (latched & (1 << bit)) else 0)
            if self._cache.get(bit) == state:
                continue
            self._cache[bit] = state
            if state[0]:
                chip.configure(bg=COLORS["chip_active"], fg=COLORS["bad"])
            elif state[1]:
                chip.configure(bg=COLORS["chip_latched"], fg=COLORS["warn"])
            else:
                chip.configure(bg=COLORS["chip_off"], fg=COLORS["muted"])

    def state(self, bit: int) -> str:
        bg = self.chips[bit].cget("bg")
        return {COLORS["chip_active"]: "active", COLORS["chip_latched"]: "latched"}.get(bg, "clear")


class Meter(tk.Canvas):
    """Thin horizontal level bar on a darker track."""

    def __init__(self, parent, height: int = 5):
        super().__init__(parent, height=px(parent, height), width=10, bg=COLORS["raised"], highlightthickness=0, bd=0)
        self._level, self._color = 0.0, COLORS["accent"]
        self._bar = self.create_rectangle(0, 0, 0, 0, width=0, fill=self._color)
        self.bind("<Configure>", lambda _e: self._draw())

    def set(self, level: float, color: str = "accent") -> None:
        level, color = min(1.0, max(0.0, level)), COLORS[color]
        if (round(level, 4), color) != (round(self._level, 4), self._color):
            self._level, self._color = level, color
            self._draw()

    def _draw(self) -> None:
        self.coords(self._bar, 0, 0, round(self.winfo_width() * self._level), self.winfo_height())
        self.itemconfigure(self._bar, fill=self._color)


class StatTile(tk.Frame):
    """Headline number: label, value, one line of context, and optionally a level bar."""

    def __init__(self, parent, label: str, meter: bool = False):
        super().__init__(parent, bg=COLORS["card"], highlightbackground=COLORS["edge"], highlightthickness=1)
        tk.Label(self, text=label, bg=COLORS["card"], fg=COLORS["muted"], font=FONT_SMALL,
                 anchor="w").pack(fill="x", padx=12, pady=(8, 0))
        self.value = tk.Label(self, text="—", bg=COLORS["card"], fg=COLORS["text"], font=FONT_VALUE, anchor="w")
        self.value.pack(fill="x", padx=12)
        self.meter = Meter(self) if meter else None
        if self.meter is not None:
            self.meter.pack(fill="x", padx=12, pady=(3, 4))
        self.sub = tk.Label(self, text="", bg=COLORS["card"], fg=COLORS["muted"], font=FONT_SMALL, anchor="w")
        self.sub.pack(fill="x", padx=12, pady=(0, 9))
        self._cache = None

    def set(self, value: str, sub: str = "", tone: str = "text", sub_tone: str = "muted") -> None:
        if self._cache != (value, sub, tone, sub_tone):
            self._cache = (value, sub, tone, sub_tone)
            self.value.configure(text=value, fg=COLORS[tone])
            self.sub.configure(text=sub, fg=COLORS[sub_tone])
