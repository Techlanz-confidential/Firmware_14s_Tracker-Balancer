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
        ttk.Label(self, textvariable=self.status_var).pack(side="left", fill="x", expand=True)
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


class FaultInjectionPage(ttk.Frame):
    """Dedicated Fault Log Testing tab for conditional dummy fault injection."""

    def __init__(self, parent, link, later, on_note: Callable[[str], None],
                 on_summary: Callable[[p.LogSummary], None], on_read_all: Callable[[], None]):
        super().__init__(parent, padding=12)
        self.link = link
        self.later = later
        self.on_note = on_note
        self.on_summary = on_summary
        self.on_read_all = on_read_all
        self.connected = False
        self.enabled_in_fw = True
        self.busy = False

        self.summary_var = tk.StringVar(value=f"Ring capacity: {p.LOG_DEPTH} records (5 pages × 25, >= 100 kept on wrap).")
        self.status_var = tk.StringVar(value="Connect to inject dummy faults into the flash fault log ring.")

        card = ttk.LabelFrame(self, text="Dummy Fault Log Injection", padding=12)
        card.pack(fill="x", pady=(0, 10))
        ttk.Label(
            card,
            text="Each button press inserts one random dummy fault record through the existing flash ring logger without disturbing live AFE fault detection.",
            wraplength=760,
        ).pack(anchor="w", pady=(0, 8))

        bar = ttk.Frame(card)
        bar.pack(fill="x", pady=(0, 6))
        self.inject_button = ttk.Button(bar, text="Inject Dummy Fault", command=self.inject_fault)
        self.inject_button.pack(side="left", padx=(0, 8))
        self.refresh_button = ttk.Button(bar, text="Read Fault Log", command=self.on_read_all)
        self.refresh_button.pack(side="left")

        ttk.Label(card, textvariable=self.summary_var).pack(anchor="w", pady=(2, 2))
        ttk.Label(card, textvariable=self.status_var).pack(anchor="w")
        self._update_controls()

    def set_connected(self, connected: bool) -> None:
        self.connected = connected
        self.busy = False
        if connected:
            self.enabled_in_fw = True
            self.status_var.set("Ready. Press 'Inject Dummy Fault' to append a random fault entry.")
        else:
            self.status_var.set("Disconnected.")
        self._update_controls()

    def set_firmware_enabled(self, enabled: Optional[bool]) -> None:
        if enabled is not None:
            self.enabled_in_fw = bool(enabled)
            if not self.enabled_in_fw:
                self.status_var.set("Dummy fault injection disabled by firmware (ENABLE_DUMMY_FAULT_INJECTION = 0).")
            self._update_controls()

    def update_summary(self, summary: p.LogSummary) -> None:
        self.summary_var.set(
            f"Stored: {summary.stored}/{summary.depth} · Newest seq #{summary.newest_seq} · "
            f"Write failures: {summary.write_failures} · {summary.status_text()}"
        )

    def _update_controls(self) -> None:
        can_inject = self.connected and self.enabled_in_fw and not self.busy
        self.inject_button.configure(state="normal" if can_inject else "disabled")
        self.refresh_button.configure(state="normal" if self.connected else "disabled")

    def inject_fault(self) -> None:
        if not self.connected or not self.enabled_in_fw or self.busy:
            return
        self.busy = True
        self._update_controls()
        self.status_var.set("Injecting random dummy fault record into flash ring…")

        def done(future: Future) -> None:
            self.busy = False
            try:
                ack = future.result()
                if ack.ok:
                    summary = p.log_summary(ack)
                    self.update_summary(summary)
                    self.on_summary(summary)
                    self.status_var.set(
                        f"Injected dummy record #{summary.newest_seq} ({summary.stored}/{summary.depth} stored)."
                    )
                    self.on_note(f"Injected dummy fault log record #{summary.newest_seq}")
                else:
                    msg = p.ACK_RESULTS.get(ack.result, f"error {ack.result}")
                    self.status_var.set(f"Dummy fault injection refused: {msg}")
                    self.on_note(f"Dummy fault injection refused: {msg}")
            except Exception as exc:
                self.status_var.set(f"Dummy fault injection failed: {exc}")
                self.on_note(f"Dummy fault injection failed: {exc}")
            self._update_controls()

        self.later(self.link.send(p.dummy_fault_command()), done)


class StorageTestPage(ttk.Frame):
    """Dedicated Storage Mode Testing tab for entering/exiting Storage and verifying passive balancing."""

    def __init__(self, parent, link, later, on_note: Callable[[str], None]):
        super().__init__(parent, padding=12)
        self.link = link
        self.later = later
        self.on_note = on_note
        self.connected = False
        self.enabled_in_fw = True

        self.mode_var = tk.StringVar(value="—")
        self.target_var = tk.StringVar(value="—")
        self.bleed_var = tk.StringVar(value="—")
        self.cells_var = tk.StringVar(value="—")
        self.status_var = tk.StringVar(value="Connect in Standby or Sleep to enter/exit Storage mode.")

        ctrl = ttk.LabelFrame(self, text="Storage Mode Enter / Exit Controls", padding=12)
        ctrl.pack(fill="x", pady=(0, 10))
        ttk.Label(
            ctrl,
            text="Uses the firmware's existing Storage state machine. Charge/Discharge transitions and passive-balancing safety guards stay active.",
            wraplength=760,
        ).pack(anchor="w", pady=(0, 8))

        bar = ttk.Frame(ctrl)
        bar.pack(fill="x", pady=(0, 6))
        self.enter_btn = ttk.Button(bar, text="Enter Storage Mode", command=lambda: self.request_storage(True))
        self.enter_btn.pack(side="left", padx=(0, 8))
        self.exit_btn = ttk.Button(bar, text="Exit Storage Mode", command=lambda: self.request_storage(False))
        self.exit_btn.pack(side="left")
        ttk.Label(ctrl, textvariable=self.status_var).pack(anchor="w")

        bal = ttk.LabelFrame(self, text="Passive Balancing & Storage Verification", padding=12)
        bal.pack(fill="x")
        for row, (label, var) in enumerate((
            ("Current State", self.mode_var),
            ("Storage Target", self.target_var),
            ("Passive Bleeding Cells (0x0083)", self.bleed_var),
            ("Cell Min / Max / Delta", self.cells_var),
        )):
            ttk.Label(bal, text=label + ":").grid(row=row, column=0, sticky="w", padx=(0, 12), pady=2)
            ttk.Label(bal, textvariable=var).grid(row=row, column=1, sticky="w", pady=2)

        self._update_controls()

    def set_connected(self, connected: bool) -> None:
        self.connected = connected
        if connected:
            self.enabled_in_fw = True
            self.status_var.set("Ready. Enter Storage Mode from Standby to observe passive balancing.")
        else:
            for var in (self.mode_var, self.target_var, self.bleed_var, self.cells_var):
                var.set("—")
            self.status_var.set("Disconnected.")
        self._update_controls()

    def set_firmware_enabled(self, enabled: Optional[bool]) -> None:
        if enabled is not None:
            self.enabled_in_fw = bool(enabled)
            if not self.enabled_in_fw:
                self.status_var.set("Manual Storage controls disabled by firmware build.")
            self._update_controls()

    def update_state(self, state: dict) -> None:
        if "chart_label" in state:
            storage_active = state.get("battery_state") == 12
            self.mode_var.set(f"{state['chart_label']} · Storage {'ACTIVE' if storage_active else 'inactive'}")
        if state.get("storage_target_mv"):
            self.target_var.set(f"{state['storage_target_mv']} mV/cell")
        if "bal_mask" in state:
            self.bleed_var.set(f"{state.get('bal_cells', 'none')} (0x{state['bal_mask']:04X})")
        if state.get("cell_delta"):
            self.cells_var.set(state["cell_delta"])

    def _update_controls(self) -> None:
        st = "normal" if self.connected and self.enabled_in_fw else "disabled"
        self.enter_btn.configure(state=st)
        self.exit_btn.configure(state=st)

    def request_storage(self, enter: bool) -> None:
        if not self.connected or not self.enabled_in_fw:
            return
        self.status_var.set("Entering Storage mode…" if enter else "Exiting Storage mode…")

        def done(future: Future) -> None:
            try:
                ack = future.result()
                if ack.ok:
                    verb = "entered" if enter else "exited"
                    self.status_var.set(f"Storage mode {verb}.")
                    self.on_note(f"Storage mode {verb}")
                else:
                    msg = p.ACK_RESULTS.get(ack.result, f"error {ack.result}")
                    self.status_var.set(f"Storage command refused: {msg}")
                    self.on_note(f"Storage command refused: {msg}")
            except Exception as exc:
                self.status_var.set(f"Storage command failed: {exc}")
                self.on_note(f"Storage command failed: {exc}")

        self.later(self.link.send(p.storage_mode_command(enter)), done)
