"""Current Calibration tab: 5 charging + 5 discharging test points and shunt entry, and the pack voltage gain."""
from __future__ import annotations

import tkinter as tk
from dataclasses import dataclass
from tkinter import ttk
from typing import Callable, Optional

from . import features
from . import protocol as p

TEST_CURRENTS_A = (10, 20, 30, 40, 50)
SHUNT_MIN_UOHM = 10.0
SHUNT_MAX_UOHM = 1000.0
CAL_SAMPLE_COUNT = 8
CAL_SAMPLE_MS = 300


@dataclass
class CalibrationPoint:
    direction: str  # "charge" or "discharge"
    nominal_a: float
    bms_a: float
    clamp_a: float


@dataclass
class CalibrationResult:
    base_shunt_x10: int
    new_shunt_x10: int
    charge_ratio: Optional[float]
    discharge_ratio: Optional[float]
    combined_ratio: float
    rep_clamp_ma: int
    rep_afe_ma: int
    point_count: int


def compute_multi_point_calibration(base_shunt_uohm: float, points: list[CalibrationPoint]) -> CalibrationResult:
    """Calculate calibrated shunt from base shunt (uOhm) and valid charge/discharge test points.

    Uses the existing BQ76952 CC Gain architecture (one effective shunt in NVM ``shuntUohmX10``
    and ``currentCalClampMa``/``currentCalAfeMa``). Because ``I_bms * R_base = V_shunt = I_clamp * R_true``,
    zero-intercept least-squares over magnitudes yields ``R_new = R_base * sum(I_bms * I_clamp) / sum(I_clamp^2)``.
    Charge and discharge ratios are computed independently as diagnostics and combined cleanly.
    """
    if not SHUNT_MIN_UOHM <= base_shunt_uohm <= SHUNT_MAX_UOHM:
        raise ValueError(f"Shunt resistance must be between {SHUNT_MIN_UOHM:g} and {SHUNT_MAX_UOHM:g} µΩ.")
    base_x10 = round(base_shunt_uohm * 10)
    if not points:
        return CalibrationResult(base_x10, base_x10, None, None, 1.0, 1, 1, 0)

    def _fit_ratio(subset: list[CalibrationPoint]) -> Optional[float]:
        if not subset:
            return None
        num = sum(abs(pt.bms_a) * abs(pt.clamp_a) for pt in subset)
        den = sum(abs(pt.clamp_a) ** 2 for pt in subset)
        if den <= 0 or num <= 0:
            raise ValueError("Calibration current values must be positive.")
        return num / den

    charge_pts = [pt for pt in points if pt.direction == "charge"]
    discharge_pts = [pt for pt in points if pt.direction == "discharge"]
    for pt in points:
        if pt.clamp_a <= 0 or pt.bms_a <= 0:
            raise ValueError(f"{pt.direction.title()} {pt.nominal_a:g} A: currents must be > 0 A.")
        ratio = pt.bms_a / pt.clamp_a
        if not 0.25 < ratio < 4.0:
            raise ValueError(f"{pt.direction.title()} {pt.nominal_a:g} A: ratio {ratio:.2f} is outside 0.25..4.0.")

    chg_ratio = _fit_ratio(charge_pts)
    dis_ratio = _fit_ratio(discharge_pts)
    combined = _fit_ratio(points)
    assert combined is not None
    if not 0.25 < combined < 4.0:
        raise ValueError("Combined calibration ratio is outside the firmware's 0.25..4.0 range.")

    new_x10 = round(base_x10 * combined)
    if not 100 <= new_x10 <= 10000:
        raise ValueError(f"Calculated shunt {new_x10 / 10:.1f} µΩ is outside the allowed 10..1000 µΩ range.")

    mean_clamp_ma = round(sum(abs(pt.clamp_a) for pt in points) * 1000 / len(points))
    mean_afe_ma = max(1, round(mean_clamp_ma * combined))
    return CalibrationResult(
        base_shunt_x10=base_x10,
        new_shunt_x10=new_x10,
        charge_ratio=chg_ratio,
        discharge_ratio=dis_ratio,
        combined_ratio=combined,
        rep_clamp_ma=mean_clamp_ma,
        rep_afe_ma=mean_afe_ma,
        point_count=len(points),
    )


class CalibrationPanel(ttk.Frame):
    """Temporary Current Calibration tab supporting 5 charge + 5 discharge points and shunt resistance."""

    def __init__(self, parent, link, later, current_ma: Callable[[], Optional[float]],
                 on_note: Optional[Callable[[str], None]] = None,
                 on_saved: Optional[Callable[[], None]] = None):
        super().__init__(parent, padding=12)
        self.link = link
        self.later = later
        self.current_ma = current_ma
        self.on_note = on_note
        self.on_saved = on_saved
        self.connected = False
        self.busy = False
        self.sampling = False
        self.fw_cal_enabled = True
        self.generation = 0
        self.poll = None
        self.stored_shunt_x10: Optional[int] = None

        self.shunt_var = tk.StringVar(value="110.0")
        self.live_bms_var = tk.StringVar(value="Live BMS CC3: —")
        self.stored_shunt_var = tk.StringVar(value="Stored NVM shunt: —")
        self.preview_var = tk.StringVar(value="Enter clamp meter observations and/or shunt resistance, then Preview or Apply.")
        self.status_var = tk.StringVar(value="Connect to the BMS to calibrate and store parameters in NVM.")

        # Row storage: key = (direction, nominal_a) -> dict(clamp_var, bms_var, sampled_from_bms, sample_btn, clamp_entry, bms_entry)
        self.rows: dict[tuple[str, int], dict] = {}
        self._build_ui()
        self._update_controls()

    def _build_ui(self) -> None:
        self.columnconfigure(0, weight=1)

        top = ttk.LabelFrame(self, text="1. Shunt Resistance & Live Reading", padding=10)
        top.grid(row=0, column=0, sticky="ew", pady=(0, 8))
        ttk.Label(top, text="Shunt Resistance (µΩ):").grid(row=0, column=0, sticky="w")
        self.shunt_entry = ttk.Entry(top, textvariable=self.shunt_var, width=12)
        self.shunt_entry.grid(row=0, column=1, sticky="w", padx=(6, 16))
        ttk.Label(top, textvariable=self.stored_shunt_var).grid(row=0, column=2, sticky="w", padx=(0, 16))
        ttk.Label(top, textvariable=self.live_bms_var).grid(row=0, column=3, sticky="w")

        points_frame = ttk.LabelFrame(
            self,
            text="2. Charging & Discharging Test Points (Nominal Current vs External Clamp Meter Reading)",
            padding=10,
        )
        points_frame.grid(row=1, column=0, sticky="nsew", pady=(0, 8))
        points_frame.columnconfigure(0, weight=1)
        points_frame.columnconfigure(1, weight=1)

        for col_idx, (direction, title) in enumerate((("charge", "Charging (10–50 A)"), ("discharge", "Discharging (10–50 A)"))):
            box = ttk.LabelFrame(points_frame, text=title, padding=8)
            box.grid(row=0, column=col_idx, sticky="nsew", padx=(0 if col_idx == 0 else 8, 0))
            for hdr_col, hdr in enumerate(("Nominal", "BMS (A)", "Clamp observed (A)", "")):
                ttk.Label(box, text=hdr).grid(row=0, column=hdr_col, sticky="w", padx=4, pady=(0, 4))

            for row_idx, nominal_a in enumerate(TEST_CURRENTS_A, start=1):
                ttk.Label(box, text=f"{nominal_a} A").grid(row=row_idx, column=0, sticky="w", padx=4, pady=1)
                bms_var = tk.StringVar(value=str(nominal_a))
                bms_entry = ttk.Entry(box, textvariable=bms_var, width=8)
                bms_entry.grid(row=row_idx, column=1, padx=4, pady=1)
                clamp_var = tk.StringVar()
                clamp_entry = ttk.Entry(box, textvariable=clamp_var, width=10)
                clamp_entry.grid(row=row_idx, column=2, padx=4, pady=1)
                btn = ttk.Button(
                    box,
                    text="Sample",
                    width=7,
                    command=lambda d=direction, n=nominal_a: self.sample_row(d, n),
                )
                btn.grid(row=row_idx, column=3, padx=(4, 0), pady=1)
                self.rows[(direction, nominal_a)] = {
                    "bms_var": bms_var,
                    "clamp_var": clamp_var,
                    "bms_entry": bms_entry,
                    "clamp_entry": clamp_entry,
                    "sample_btn": btn,
                }

        bottom = ttk.Frame(self)  # sections 3 and 4 side by side: the tab has to fit a small screen
        bottom.grid(row=2, column=0, sticky="ew")
        bottom.columnconfigure((0, 1), weight=1, uniform="half")
        actions = ttk.LabelFrame(bottom, text="3. Calibration Processing & NVM Persistence", padding=10)
        with_pack = features.BMS_PACK_GAIN_CAL_ENABLED
        actions.grid(row=0, column=0, columnspan=1 if with_pack else 2, sticky="nsew", padx=(0, 8 if with_pack else 0))
        btn_bar = ttk.Frame(actions)
        btn_bar.pack(fill="x", pady=(0, 6))
        self.preview_btn = ttk.Button(btn_bar, text="Preview calibration", command=self.preview)
        self.preview_btn.pack(side="left", padx=(0, 6))
        self.apply_btn = ttk.Button(btn_bar, text="Apply & Save to NVM", command=self.apply_calibration)
        self.apply_btn.pack(side="left", padx=(0, 6))
        self.clear_btn = ttk.Button(btn_bar, text="Clear points", command=self.clear_points)
        self.clear_btn.pack(side="left")
        ttk.Label(actions, textvariable=self.preview_var, wraplength=520).pack(anchor="w", pady=(2, 2))
        ttk.Label(actions, textvariable=self.status_var, wraplength=520).pack(anchor="w")

        pack = ttk.LabelFrame(bottom, text="4. Pack Voltage (AFE gain of the PACK pin)", padding=10)
        if with_pack:
            pack.grid(row=0, column=1, sticky="nsew")
        self.pack_frame = pack
        ttk.Label(pack, text="Meter reading on the pack (V):").grid(row=0, column=0, sticky="w")
        self.pack_var = tk.StringVar()
        self.pack_entry = ttk.Entry(pack, textvariable=self.pack_var, width=10)
        self.pack_entry.grid(row=0, column=1, padx=(6, 12))
        self.pack_btn = ttk.Button(pack, text="Calibrate & Save", command=self.calibrate_pack)
        self.pack_btn.grid(row=0, column=2, padx=(0, 6))
        self.pack_factory_btn = ttk.Button(pack, text="Back to factory trim",
                                           command=lambda: self.calibrate_pack(factory=True))
        self.pack_factory_btn.grid(row=0, column=3)
        self.pack_info_var = tk.StringVar(value="AFE gain: —")
        ttk.Label(pack, textvariable=self.pack_info_var, wraplength=520).grid(row=1, column=0, columnspan=4, sticky="w",
                                                                               pady=(6, 0))

    def calibrate_pack(self, factory: bool = False) -> None:
        """Standby, no current: the board measures PACK for about 2 s and stages the new gain."""
        if not self.connected or self.busy or self.sampling:
            return
        meter_mv = None
        if not factory:
            try:
                meter_mv = round(float(self.pack_var.get().strip()) * 1000)
                p.pack_cal_start(meter_mv)
            except (ValueError, OverflowError):
                self.status_var.set("Enter the pack voltage from the meter in volts, for example 50.12.")
                return
        self._stop_poll()
        self.busy = True
        self._update_controls()
        generation = self.generation
        self.status_var.set("Staging the factory trim…" if factory else "Measuring the PACK pin (about 2 s)…")

        def finished(future) -> None:
            if generation != self.generation:
                return
            self.busy = False
            try:
                self._show_pack(future.result())
                self._poll_status("Pack voltage calibration")
            except Exception as exc:
                self.status_var.set(f"Pack calibration failed: {exc}")
                if self.on_note:
                    self.on_note(f"Pack calibration refused: {exc}")
            self._update_controls()

        self.later(self.link.calibrate_pack(meter_mv), finished)

    def _show_pack(self, cal: p.PackCal) -> None:
        def name(gain: int) -> str:
            return "factory trim" if gain == 0 else str(gain)
        text = f"Saved AFE gain: {name(cal.gain)}"
        if cal.staged_gain != cal.gain:
            text += f" · New: {name(cal.staged_gain)}"
        if cal.used_gain:
            text += f" · In use: {cal.used_gain}"
        self.pack_info_var.set(f"{text} · PACK now {cal.pack_mv / 1000:.2f} V")

    def _refresh_pack(self) -> None:
        """Best effort: firmware without command 0x22 refuses it and the line stays as it is."""
        if not features.BMS_PACK_GAIN_CAL_ENABLED:
            return
        generation = self.generation

        def done(future) -> None:
            if generation == self.generation and future.exception() is None:
                self._show_pack(future.result())

        self.later(self.link.pack_cal_info(), done)

    def set_connected(self, connected: bool) -> None:
        if self.connected == connected:
            return
        self.generation += 1
        self.connected = connected
        self.busy = False
        self.sampling = False
        self._stop_poll()
        if not connected:
            self.stored_shunt_x10 = None
            self.stored_shunt_var.set("Stored NVM shunt: —")
            self.live_bms_var.set("Live BMS CC3: —")
            self.pack_info_var.set("AFE gain: —")
            self.status_var.set("Disconnected. Reconnect in Standby to calibrate.")
        else:
            self.fw_cal_enabled = True
            self.status_var.set("Connected. Enter test points or shunt resistance, then Apply & Save to NVM.")
        self._update_controls()

    def set_board_capabilities(self, cal_enabled: Optional[bool]) -> None:
        if cal_enabled is not None:
            self.fw_cal_enabled = bool(cal_enabled)
            if not self.fw_cal_enabled:
                self.status_var.set("Shunt calibration writes disabled by firmware build.")
            self._update_controls()

    def set_live_current(self, current_ma: Optional[float]) -> None:
        if current_ma is None:
            self.live_bms_var.set("Live BMS CC3: —")
        else:
            self.live_bms_var.set(f"Live BMS CC3: {current_ma / 1000:+.2f} A")

    def on_config_loaded(self, record: dict, shunt_cal_enabled: Optional[bool] = None) -> None:
        if shunt_cal_enabled is not None:
            self.fw_cal_enabled = bool(shunt_cal_enabled)
        if "shuntUohmX10" in record:
            self.stored_shunt_x10 = int(record["shuntUohmX10"])
            uohm = self.stored_shunt_x10 / 10.0
            self.stored_shunt_var.set(f"Stored NVM shunt: {uohm:.1f} µΩ")
            if not self.busy and not self.sampling:
                self.shunt_var.set(f"{uohm:.1f}")
        self._refresh_pack()
        self._update_controls()

    def _stop_poll(self) -> None:
        if self.poll is not None:
            self.after_cancel(self.poll)
            self.poll = None

    def _update_controls(self) -> None:
        can_edit = self.connected and not self.busy and not self.sampling and self.fw_cal_enabled
        for widget in (self.shunt_entry, self.apply_btn):
            widget.configure(state="normal" if can_edit else "disabled")
        pack_ok = self.connected and not self.busy and not self.sampling  # not tied to the shunt build switch
        for widget in (self.pack_entry, self.pack_btn, self.pack_factory_btn):
            widget.configure(state="normal" if pack_ok else "disabled")
        for row in self.rows.values():
            row["sample_btn"].configure(state="normal" if can_edit else "disabled")
        self.preview_btn.configure(state="normal" if not self.busy and not self.sampling else "disabled")
        self.clear_btn.configure(state="normal" if not self.busy and not self.sampling else "disabled")

    def sample_row(self, direction: str, nominal_a: int) -> None:
        """Sample live BMS CC3 current over ~2.4 s and populate the row's BMS field."""
        if not self.connected or self.busy or self.sampling:
            return
        self.sampling = True
        self._update_controls()
        generation = self.generation
        samples: list[Optional[float]] = []
        self.status_var.set(f"Sampling BMS current for {direction} {nominal_a} A…")

        def step() -> None:
            if generation != self.generation:
                return
            samples.append(self.current_ma())
            if len(samples) < CAL_SAMPLE_COUNT:
                self.after(CAL_SAMPLE_MS, step)
                return
            self.sampling = False
            valid = [s for s in samples if s is not None]
            if not valid:
                self.status_var.set("No live BMS current reading yet. Wait for telemetry.")
            else:
                mean_a = abs(sum(valid) / len(valid)) / 1000.0
                self.rows[(direction, nominal_a)]["bms_var"].set(f"{mean_a:.2f}")
                self.status_var.set(f"Captured {direction} {nominal_a} A BMS reading: {mean_a:.2f} A.")
            self._update_controls()

        self.after(CAL_SAMPLE_MS, step)

    def clear_points(self) -> None:
        for (direction, nominal_a), row in self.rows.items():
            row["bms_var"].set(str(nominal_a))
            row["clamp_var"].set("")
        self.preview_var.set("Inputs cleared.")

    def collect_result(self) -> CalibrationResult:
        try:
            base_uohm = float(self.shunt_var.get().strip())
        except ValueError as exc:
            raise ValueError("Enter a valid shunt resistance in µΩ (e.g. 110.0).") from exc

        points: list[CalibrationPoint] = []
        for (direction, nominal_a), row in self.rows.items():
            clamp_text = row["clamp_var"].get().strip()
            if not clamp_text:
                continue
            try:
                clamp_a = float(clamp_text)
                bms_a = float(row["bms_var"].get().strip())
            except ValueError as exc:
                raise ValueError(f"{direction.title()} {nominal_a} A: enter numeric current values.") from exc
            points.append(CalibrationPoint(direction, float(nominal_a), bms_a, clamp_a))

        return compute_multi_point_calibration(base_uohm, points)

    def preview(self) -> Optional[CalibrationResult]:
        try:
            res = self.collect_result()
        except ValueError as exc:
            self.preview_var.set(f"Validation error: {exc}")
            return None
        chg = f"{res.charge_ratio:.4f}" if res.charge_ratio is not None else "—"
        dis = f"{res.discharge_ratio:.4f}" if res.discharge_ratio is not None else "—"
        self.preview_var.set(
            f"Points used: {res.point_count} · Charge factor: {chg} · Discharge factor: {dis} · "
            f"Combined: {res.combined_ratio:.4f} · Effective shunt: {res.new_shunt_x10 / 10:.1f} µΩ "
            f"({res.new_shunt_x10} × 0.1 µΩ)"
        )
        return res

    def apply_calibration(self) -> None:
        if not self.connected or self.busy or self.sampling or not self.fw_cal_enabled:
            return
        res = self.preview()
        if res is None:
            return
        self._stop_poll()
        self.busy = True
        self._update_controls()
        generation = self.generation
        self.status_var.set(
            f"Staging shunt {res.new_shunt_x10 / 10:.1f} µΩ and submitting for NVM save…"
        )

        def finished(future) -> None:
            if generation != self.generation:
                return
            self.busy = False
            try:
                future.result()
                self._poll_status()
            except Exception as exc:
                self.status_var.set(f"Calibration failed: {exc}")
                if self.on_note:
                    self.on_note(f"Calibration submit refused: {exc}")
            self._update_controls()

        self.later(self.link.apply_calibration(res.new_shunt_x10, res.rep_clamp_ma, res.rep_afe_ma), finished)

    def _poll_status(self, title: str = "Current calibration") -> None:
        if not self.connected or self.busy:
            return
        self.poll = None
        generation = self.generation
        self.busy = True
        self._update_controls()

        def done(future) -> None:
            if generation != self.generation:
                return
            self.busy = False
            try:
                status = future.result()
                if status.state == 2:
                    self.status_var.set(
                        f"Submitted! Click 'SW1 (Confirm Config)' now to save to NVM ({status.seconds_left} s left)."
                    )
                    self.poll = self.after(400, lambda: self._poll_status(title))
                else:
                    msg = p.CFG_RESULTS.get(status.result, f"result {status.result}")
                    self.status_var.set(f"Calibration result: {msg}.")
                    if self.on_note:
                        self.on_note(f"{title}: {msg}")
                    if status.result == 1 and self.on_saved:
                        self.on_saved()
            except Exception as exc:
                self.status_var.set(f"Calibration status failed: {exc}")
            self._update_controls()

        self.later(self.link.config_status(), done)
