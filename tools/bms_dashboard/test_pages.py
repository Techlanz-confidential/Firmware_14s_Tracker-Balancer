"""Modular development & testing GUI pages and SW1 configuration confirmation strip."""
from __future__ import annotations

import tkinter as tk
from concurrent.futures import Future
from tkinter import ttk
from typing import Callable, Optional

from . import protocol as p


class Sw1ConfirmBar(ttk.Frame):
    """Isolated SW1 software button strictly for configuration confirmation (Standby only)."""

    def __init__(self, parent, link, later, on_note: Callable[[str], None]):
        super().__init__(parent, padding=(12, 4))
        self.link = link
        self.later = later
        self.on_note = on_note
        self.connected = False
        self.enabled_in_fw = True
        self.status_var = tk.StringVar(value="SW1 Simulation (Config Confirmation Only): Disconnected")

        self.button = ttk.Button(self, text="SW1 (Confirm Config)", command=self.trigger_sw1)
        self.button.pack(side="left", padx=(0, 10))
        ttk.Label(self, textvariable=self.status_var, style="Muted.TLabel").pack(side="left", fill="x", expand=True)
        self._update_controls()

    def set_connected(self, connected: bool) -> None:
        self.connected = connected
        if connected:
            self.enabled_in_fw = True
            self.status_var.set("SW1 Simulation (Config Confirmation Only): Use while config/threshold awaits confirmation in Standby.")
        else:
            self.status_var.set("SW1 Simulation (Config Confirmation Only): Disconnected")
        self._update_controls()

    def set_firmware_enabled(self, enabled: Optional[bool]) -> None:
        if enabled is not None:
            self.enabled_in_fw = bool(enabled)
            if not self.enabled_in_fw:
                self.status_var.set("SW1 Simulation disabled by firmware build.")
            self._update_controls()

    def _update_controls(self) -> None:
        state = "normal" if self.connected and self.enabled_in_fw else "disabled"
        self.button.configure(state=state)

    def trigger_sw1(self) -> None:
        if not self.connected or not self.enabled_in_fw:
            return
        self.status_var.set("Sending SW1 config confirmation pulse…")

        def done(future: Future) -> None:
            try:
                ack = future.result()
                if ack.ok:
                    self.status_var.set("SW1 config confirmation triggered (chart enters state 5 to save NVM).")
                    self.on_note("Software SW1 triggered for configuration confirmation")
                else:
                    msg = p.ACK_RESULTS.get(ack.result, f"error {ack.result}")
                    self.status_var.set(f"SW1 refused: {msg}")
                    self.on_note(f"SW1 confirm refused: {msg}")
            except Exception as exc:
                self.status_var.set(f"SW1 command failed: {exc}")
                self.on_note(f"SW1 command failed: {exc}")

        self.later(self.link.send(p.sw1_confirm_command()), done)


class SocTestPage(ttk.Frame):
    """Dedicated SOC Testing tab separate from SW1 and normal operational controls."""

    def __init__(self, parent, link, later, on_note: Callable[[str], None]):
        super().__init__(parent, padding=12)
        self.link = link
        self.later = later
        self.on_note = on_note
        self.connected = False
        self.enabled_in_fw = True

        self.soc_var = tk.StringVar(value="—")
        self.state_var = tk.StringVar(value="—")
        self.cycles_var = tk.StringVar(value="—")
        self.status_var = tk.StringVar(value="Connect to trigger the SOC indicator test.")

        card = ttk.LabelFrame(self, text="SOC Indicator Testing (Separate from SW1)", padding=12)
        card.pack(fill="x", pady=(0, 10))
        ttk.Label(
            card,
            text="Triggers the board's existing SOC indicator sequence (REG2 3.3 V + UART2 LOAD frame) without affecting SOC estimation or SW1.",
            wraplength=760,
        ).pack(anchor="w", pady=(0, 8))

        self.test_button = ttk.Button(card, text="Run SOC Test", command=self.trigger_soc_test)
        self.test_button.pack(anchor="w", pady=(0, 8))
        ttk.Label(card, textvariable=self.status_var).pack(anchor="w")

        diag = ttk.LabelFrame(self, text="Live SOC Diagnostics (Read-Only)", padding=12)
        diag.pack(fill="x")
        for row, (label, var) in enumerate((
            ("Reported SOC", self.soc_var),
            ("Battery Chart State", self.state_var),
            ("Cycle Counter", self.cycles_var),
        )):
            ttk.Label(diag, text=label + ":").grid(row=row, column=0, sticky="w", padx=(0, 12), pady=2)
            ttk.Label(diag, textvariable=var).grid(row=row, column=1, sticky="w", pady=2)

        self._update_controls()

    def set_connected(self, connected: bool) -> None:
        self.connected = connected
        if connected:
            self.enabled_in_fw = True
            self.status_var.set("Ready. Press 'Run SOC Test' to test the SOC indicator display.")
        else:
            self.soc_var.set("—")
            self.state_var.set("—")
            self.cycles_var.set("—")
            self.status_var.set("Disconnected.")
        self._update_controls()

    def set_firmware_enabled(self, enabled: Optional[bool]) -> None:
        if enabled is not None:
            self.enabled_in_fw = bool(enabled)
            if not self.enabled_in_fw:
                self.status_var.set("SOC test trigger disabled by firmware build.")
            self._update_controls()

    def update_state(self, state: dict) -> None:
        if "soc" in state:
            self.soc_var.set(f"{state['soc']}%" if state.get("model_ready") else "Awaiting valid samples")
        if "chart_label" in state:
            self.state_var.set(state["chart_label"])
        if "matlab_cycle_count" in state:
            self.cycles_var.set(f"{state['matlab_cycle_count']:g} (partial {state.get('partial_cycles', 0.0):.3f})")

    def _update_controls(self) -> None:
        self.test_button.configure(state="normal" if self.connected and self.enabled_in_fw else "disabled")

    def trigger_soc_test(self) -> None:
        if not self.connected or not self.enabled_in_fw:
            return
        self.status_var.set("Requesting SOC indicator display test…")

        def done(future: Future) -> None:
            try:
                ack = future.result()
                if ack.ok:
                    self.status_var.set("SOC display test started (REG2 on, UART LOAD transmitted for 10 s).")
                    self.on_note("SOC indicator test triggered")
                else:
                    msg = p.ACK_RESULTS.get(ack.result, f"error {ack.result}")
                    self.status_var.set(f"SOC test refused: {msg}")
                    self.on_note(f"SOC test refused: {msg}")
            except Exception as exc:
                self.status_var.set(f"SOC test failed: {exc}")
                self.on_note(f"SOC test failed: {exc}")

        self.later(self.link.send(p.soc_test_command()), done)
