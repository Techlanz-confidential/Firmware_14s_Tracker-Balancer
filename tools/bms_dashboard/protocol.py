"""Compact BMS telemetry protocol (firmware 3_BLE/bms_telemetry.h), faults and recovery subset.

Pure functions and dataclasses only: no BLE, no UI, so everything here is unit tested.
"""
from __future__ import annotations

import struct
from dataclasses import dataclass, field
from typing import Optional

from . import features

SERVICE_UUID = "0000fff0-0000-1000-8000-00805f9b34fb"
CMD_UUID = "0000fff3-0000-1000-8000-00805f9b34fb"
DATA_UUID = "0000fff4-0000-1000-8000-00805f9b34fb"
COMPANY_ID = 0xFFFF
FRAME_LEN = 20
PROTOCOL = 5

# Commands (bms_telemetry.h). Each is four bytes; the ACK frame 0xA6 answers it.
THRESHOLD_FIELDS = ("covTripMv", "covClearMv", "cuvTripMv", "cuvClearMv", "covDelayMs", "cuvDelayMs",
                    "fullChargeMv", "otTripDc", "otClearDc", "utTripDc", "utClearDc", "cellMap")
CURRENT_THRESHOLD_FIELDS = ("occTrip10mA", "occDelayMs", "ocd1Trip10mA", "ocd1DelayMs",
                            "ocd2Trip10mA", "ocd2DelayMs")
PACK_VOLTAGE_THRESHOLD_FIELDS = ("packOvTrip10mV", "packOvClear10mV", "packUvTrip10mV",
                                 "packUvClear10mV", "packOvDelayMs", "packUvDelayMs", "shutdownMv")
TEMP_TIME_FIELDS = ("otDetectS", "otRecoveryS", "utDetectS", "utRecoveryS")  # ids 25..28, one byte each in 0xB5
ALL_THRESHOLD_FIELDS = THRESHOLD_FIELDS + CURRENT_THRESHOLD_FIELDS + PACK_VOLTAGE_THRESHOLD_FIELDS + TEMP_TIME_FIELDS
CMD_READ_THRESHOLDS = 0x10
CMD_REG2 = 0x15
CMD_FIND = 0x1D  # find-my-battery: 1 start (REG2 + buzzer, 10 s), 0 stop
CMD_BUZZER = 0x24  # the whole buzzer: 1 on, 0 off
CMD_FAULT_LOG = 0x16
CMD_INFO = 0x17
CMD_CFG_READ = 0x18
CMD_CFG_WRITE = 0x19
CMD_CFG_COMMIT = 0x1A
CMD_CUSTOM_OCV = 0x20
FRAME_CUSTOM_OCV = 0xB6
CMD_PACK_CAL = 0x22
CMD_CUR_CAL = 0x23  # multi-point current calibration, buildMode 2
CUR_CAL_POINTS = 10
PACK_CAL_IDLE, PACK_CAL_MEASURING, PACK_CAL_STAGED, PACK_CAL_FAILED = range(4)
CMD_TEST = 0x1E
CELL_MAP = {12: 0xC3FF, 14: 0xCFFF}[features.BOARD_CELLS]  # AFE inputs with a cell: VC15 and VC16 are the last two
TEST_SW1_CONFIRM = 0x01
TEST_SOC_DISPLAY = 0x02
TEST_STORAGE = 0x03  # in every firmware build
CFG_SUMMARY_ONLY = 0xFF
LOG_SUMMARY_ONLY = 0xFF
LOG_DEPTH = 420  # bms_fault_log.h (48-byte record: 10 x 42; 210 with 96 bytes, up to 0.6.55)
LOG_AGE_MAX = LOG_DEPTH - 1  # from 255 on in the long form of the command (0.6.56)

ACK_RESULTS = {0: "ok", 1: "bad length", 2: "bad field id", 3: "out of range",
               4: "NVM write failed", 5: "unknown command", 6: "disabled in this build",
               7: "refused: only allowed while the BMS is in Standby (or nothing staged)"}

AFE_STATES = {0: "Idle", 1: "Probing", 2: "Writing settings", 3: "Verifying settings",
              4: "Measuring", 5: "Waiting for I2C recovery", 6: "Backing off after a failed step",
              7: "Disabling AFE sleep", 8: "Switching REG2", 9: "Regulator OTP provisioning"}

# Regulator OTP provisioning report, frame 0xB2 (provisioning images only; bq76952_sm.h BmsAfe_OtpOutcome).
OTP_MODES = {1: "TRIAL", 2: "BURN"}
OTP_OUTCOMES = {0: "not run", 1: "running", 2: "ALREADY PROVISIONED (REG0 on, REG12 0xCD)",
                3: "refused: power-cycle the AFE first (POR = 0 or CONFIG_UPDATE open)",
                4: "refused: AFE not in FULLACCESS", 5: "refused: a regulator is already on at another setting",
                6: "refused: RAM read-back differs", 7: "refused: OTP_WR_CHECK failed (BAT 10-12 V, <= 45 °C?)",
                8: "TRIAL OK: RAM written, check passed, nothing burned", 9: "BURNED",
                10: "OTP_WRITE answered without success", 11: "I2C error"}


def otp_text(raw: bytes) -> str:
    """One line for frame 0xB2."""
    mode, outcome = raw[2], raw[3]
    flags = raw[16]
    text = f"{OTP_MODES.get(mode, mode)} image: {OTP_OUTCOMES.get(outcome, outcome)}"
    if outcome in (6, 7, 8, 9, 10, 11) or raw[8] != raw[6] or raw[9] != raw[7]:
        text += (f" · REG0 0x{raw[6]:02X}→0x{raw[8]:02X} · REG12 0x{raw[7]:02X}→0x{raw[9]:02X}"
                 f" · check 0x{raw[10]:02X}")
    if flags & 4:
        text += f" · write 0x{raw[13]:02X}"
    if outcome == 11 and flags & 4:
        text += " (OTP_WRITE was sent: power-cycle and run again; ALREADY PROVISIONED means it burned)"
    if outcome in (8, 9) and flags & 2:
        text += " · REG1 on now"
    if not flags & 1 and outcome in (6, 7, 8, 9, 10, 11):
        text += " · CONFIG_UPDATE may still be open"
    return text
AFE_ERRORS = {0: "none", 1: "NACK", 2: "timeout", 3: "bus error", 4: "wrong device / not ready",
              5: "subcommand not echoed", 6: "checksum", 7: "CONFIG_UPDATE stuck",
              8: "setting read back different", 9: "sealed", 10: "I2C driver would not open"}
THRESHOLD_SOURCES = {0: "none", 1: "NVM", 2: "defaults", 3: "defaults (NOT stored)"}


AFE_ERRORS = {0: "none", 1: "NACK", 2: "timeout", 3: "bus error", 4: "wrong device / not ready",
              5: "subcommand not echoed", 6: "checksum", 7: "CONFIG_UPDATE stuck",
              8: "setting read back different", 9: "sealed", 10: "I2C driver would not open"}
THRESHOLD_SOURCES = {0: "none", 1: "NVM", 2: "defaults", 3: "defaults (NOT stored)"}

# The frozen fault map (2_AFE_Layer/bms_faults.h).
FAULT_BITS = {0: "Cell overvoltage", 1: "Cell undervoltage", 2: "Charge overcurrent",
              3: "Discharge overcurrent", 4: "Pack overvoltage", 5: "Pack undervoltage",
              6: "Current sensor fault", 7: "Undertemperature",
              8: "AFE chip overtemperature", 9: "Thermistor open or shorted",
              12: "Overtemperature", 13: "Open cell wire",
              14: "AFE sealed", 15: "AFE power-on reset",
              24: "AFE read error, retrying", 25: "I2C restarted", 26: "BLE send error", 27: "Storage error",
              28: "AFE internal failure", 31: "AFE communication lost"}
PERIPHERAL_MAP_BITS = (24, 25, 26, 27)  # the peripheral byte again, as part of the one map
SNAP_CURRENT, SNAP_TEMP, SNAP_AFE = (2, 3, 6), (7, 12), (8,)  # what a log record holds; the others: cell voltages
STATE_BITS = (14, 15)  # states rather than faults
PERIPHERAL_BITS = {0: "AFE retry", 1: "I2C recovery", 2: "BLE notify error", 3: "Usage storage"}

REG2_OUTCOMES = {0: "No request since boot", 1: "Pending", 2: "Switched on", 3: "Switched off",
                 4: "Refused: AFE sealed or not ready", 5: "Refused: CONFIG_UPDATE or AFE reset pending",
                 6: "Refused: REG1 is not 3.3 V on", 7: "Refused: REG2 powers up at another voltage",
                 8: "Failed: I2C error (not retried)", 9: "Reverted: AFE reset since",
                 10: "Expired: AFE was not measuring"}
REG2_LIVE = {0: "Power-up setting", 1: "On (commanded)", 2: "Off (commanded)", 3: "Unknown (write failed part way)"}

DISCONNECT_REASONS = {0x08: "supervision timeout", 0x13: "central closed the link",
                      0x16: "closed by the board", 0x22: "LL response timeout",
                      0x28: "instant passed", 0x3B: "unacceptable parameters",
                      0x3D: "MIC failure", 0x3E: "failed to establish"}

LOG_FMT = "<IIIII5H3h3sBBBBBBBH"
assert struct.calcsize(LOG_FMT) == 48


def fault_names(mask: int, bits: dict[int, str] = FAULT_BITS) -> list[str]:
    return [name for bit, name in sorted(bits.items()) if mask & (1 << bit)]


def describe_mask(mask: int, bits: dict[int, str] = FAULT_BITS) -> str:
    names = fault_names(mask, bits)
    unknown = mask & ~sum(1 << bit for bit in bits)
    if unknown:
        names.append(f"other 0x{unknown:08X}")
    return ", ".join(names) if names else "none"


def disconnect_text(reason: int) -> str:
    return f"0x{reason:02X} {DISCONNECT_REASONS.get(reason, 'other')}"


# PMCTL RSTSTA (driverlib hw_pmctl.h), raw in 0xA8 [16..19].
RESET_SOURCES = {0: "power-on", 1: "reset pin", 2: "VDDS loss", 4: "VDDR loss", 6: "system reset"}
SYSTEM_RESET_SOURCES = {0x0: "LF clock loss", 0x1: "CPU reset", 0x2: "CPU lockup", 0x3: "watchdog",
                        0x4: "firmware (Power_reset)", 0x5: "debugger (SWD)", 0x6: "analog FSM timeout",
                        0xE: "analog error", 0xF: "digital error"}


def reset_register_text(value: int) -> str:
    """Why the MCU last started, from the raw PMCTL RSTSTA word."""
    source = value & 0x7
    if value & 0x20000:  # SDDET: woke from shutdown
        text = "wake from shutdown" + (" (IO)" if value & 0x10000 else " (debugger)")
    elif source == 6:
        text = SYSTEM_RESET_SOURCES.get((value >> 4) & 0xF, f"system source {(value >> 4) & 0xF}")
    else:
        text = RESET_SOURCES.get(source, f"source {source}")
    if value & 0x8:
        text += ", thermal shutdown"
    return text


# bms_recovery.h BMS_RECOVERY_*: why the firmware reset itself (0xAD [15..18]).
STACK_ASSERTS = {0x02: "internal error", 0x03: "hardware error", 0x04: "out of memory", 0x05: "ICall abort",
                 0x06: "ICall timeout (stack hung)", 0x07: "wrong API call", 0x08: "HCI hardware error",
                 0x09: "RF driver error", 0x0A: "unexpected error", 0x0B: "task stack overflow",
                 0x0C: "RNG init failure"}


def self_reset_text(source: int, code: int, sub: int, minutes: int) -> str:
    if source == 0:
        return "none recorded"
    after = f"after {'254+' if minutes == 255 else minutes} min"
    if source == 1:
        text = f"BLE stack assert: {STACK_ASSERTS.get(code, f'cause 0x{code:02X}')}"
        if code == 0x0B and 32 <= sub < 127:
            text += f" (task {chr(sub)}..)"
        elif sub:
            text += f" (sub 0x{sub:02X})"
    elif source == 2:
        text = f"link the stack would not end ({code} disconnect requests, last status 0x{sub:02X})"
    elif source == 3:
        step = {1: "telemetry service", 2: "advertising"}.get(code, f"step {code}")
        text = f"BLE start-up failed: {step} (status 0x{sub:02X})"
    else:
        text = f"code {source}/{code}/{sub}"
    return f"{text}, {after}"


# ----------------------------------------------------------------------------- commands

def command(cmd: int, a: int = 0, b: int = 0, c: int = 0) -> bytes:
    for value in (cmd, a, b, c):
        if not 0 <= value <= 0xFF:
            raise ValueError("command bytes are 0..255")
    return bytes((cmd, a, b, c))


def reg2_command(on: bool) -> bytes:
    return command(CMD_REG2, 1 if on else 0)


def find_command(start: bool = True) -> bytes:
    return command(CMD_FIND, 1 if start else 0)


def sw1_confirm_command() -> bytes:
    return command(CMD_TEST, TEST_SW1_CONFIRM)


def soc_test_command() -> bytes:
    return command(CMD_TEST, TEST_SOC_DISPLAY)


CHART_STORAGE = 12
STORAGE_REFUSALS = {
    1: "the board must be in Standby or Sleep, with no configuration change waiting for SW1",
    2: "a fault is active",
    3: "every cell is already at the storage voltage",
    4: "cells cannot be bled now: check that all enabled thermistors read 10 to 60 °C, that charging "
       "is not cut by a protection, and that no cell is at its overvoltage limit",
}


def storage_command(start: bool) -> bytes:
    return command(CMD_TEST, TEST_STORAGE, 1 if start else 0)


def storage_answer(ack: Ack) -> tuple[Optional[str], int]:
    """(why it was refused or None, target in mV) from the ACK of storage_command."""
    if ack.result == 5:
        return "this firmware has no storage command", 0
    reason, target = struct.unpack_from("<BH", ack.extra, 0)
    if ack.ok:
        return None, target
    return STORAGE_REFUSALS.get(reason, ACK_RESULTS.get(ack.result, str(ack.result))), target


def pack_cells(mask: int) -> list[int]:
    """Cell numbers of the pack for an AFE mask (12S: VC1..VC10 are 1..10, VC15 and VC16 are 11 and 12)."""
    fitted = [bit for bit in range(16) if CELL_MAP & (1 << bit)]
    return [number for number, bit in enumerate(fitted, start=1) if mask & (1 << bit)]


def format_balance_mask(mask: int) -> str:
    cells = [f"VC{bit + 1}" for bit in range(16) if mask & (1 << bit)]
    return ", ".join(cells) if cells else "none"


def log_command(age: int) -> bytes:
    if isinstance(age, bool) or not isinstance(age, int) or (age != LOG_SUMMARY_ONLY and not 0 <= age < LOG_SUMMARY_ONLY):
        raise ValueError("fault log age is 0..254 or 0xFF")
    return command(CMD_FAULT_LOG, age)


def log_record_command(age: int) -> bytes:
    """Any record, 255 too: 0x16 FF 00 00 alone would ask for the summary."""
    if age >= LOG_SUMMARY_ONLY:
        return command(CMD_FAULT_LOG, age & 0xFF, age >> 8, 1)
    return log_command(age)


def buzzer_command(on: bool) -> bytes:
    return command(CMD_BUZZER, 1 if on else 0)


def info_command() -> bytes:
    return command(CMD_INFO)


CMD_SET_CLOCK = 0x13
CMD_READ_CLOCK = 0x14
# BmsUsage_SetEpoch accepts civil UTC seconds through year 9999. Zero means unset.
CLOCK_MAX = 253402300799


def clock_read_command() -> bytes:
    return command(CMD_READ_CLOCK)


def clock_set_command(epoch: int) -> bytes:
    if isinstance(epoch, bool) or not isinstance(epoch, int) or not 1 <= epoch <= CLOCK_MAX:
        raise ValueError("clock is Unix seconds through year 9999")
    return struct.pack("<BQ", CMD_SET_CLOCK, epoch)


def clock_epoch(ack: Ack) -> int:
    """Unix seconds from a 0x13 or 0x14 acknowledgement. Zero means not synchronized."""
    if len(ack.extra) < 8:
        raise ValueError("clock acknowledgement is missing the time")
    return struct.unpack_from("<Q", ack.extra)[0]


def decode_thresholds(data: bytes) -> dict[str, int]:
    """Decode concatenated 0xA4 + 0xA5 (+ optional 0xB5 Pack OV/UV) payloads."""
    if len(data) < 36:
        raise ValueError("threshold payload must be at least 36 bytes (0xA4 + 0xA5)")
    values = dict(zip(THRESHOLD_FIELDS, struct.unpack_from("<7H4hH", data, 0)))
    extra = struct.unpack_from("<6H", data, 24)
    if any(extra):
        values.update(zip(CURRENT_THRESHOLD_FIELDS, extra))
    if len(data) >= 48:
        values.update(zip(PACK_VOLTAGE_THRESHOLD_FIELDS, struct.unpack_from("<7H" if len(data) >= 50 else "<6H", data, 36)))
    if len(data) >= 54 and any(data[50:54]):  # 0: firmware up to 0.6.56, one common delay
        values.update(zip(TEMP_TIME_FIELDS, data[50:54]))
    return values


# ----------------------------------------------------------------------------- frames

@dataclass
class Status:            # 0xA3
    safety: tuple[int, int, int]
    afe_state: int
    last_error: int
    config_flags: int
    applied_crc: int
    stored_crc: int
    source: int
    bus_recoveries: int
    failed_reads: int
    uptime_s: int


@dataclass
class Health:            # 0xA7
    uptime_ms: int
    cycles: int
    notify_failures: int


@dataclass
class Memory:            # 0xA8
    disconnects: int
    last_reason: int
    reset_reason: int
    heap_free: int = 0
    heap_min_free: int = 0
    heap_largest_block: int = 0
    heap_free_blocks: int = 0
    heap_allocs: int = 0


@dataclass
class Peripheral:        # 0xAA byte 15
    active: int
    latched: int


@dataclass
class FaultMap:          # 0xAB
    active: int
    latched: int
    cycle: int
    reg2_outcome: int
    reg2_live: int
    reg12_config: int
    reg12_sent: int
    log_seq16: int


@dataclass
class Ack:               # 0xA6
    cmd: int
    result: int
    extra: bytes

    @property
    def ok(self) -> bool:
        return self.result == 0


@dataclass
class LogPart:           # 0xAC
    age: int
    part: Optional[int]  # 0.., or None when the record is missing
    data: bytes
    total: int = 3       # parts in the record: 3 (48 B), 5 (80 B), or 6 (96 B); age: its low byte


@dataclass
class AdvertisingStats:  # 0xAD
    published: int
    refused: int
    reenabled: int
    last_status: int
    attached: bool
    link_drops: int = 0          # [12..13] stalled-link disconnect requests since boot
    last_drop_status: int = 0xFF  # [14] status of the last one, 0xFF = none
    self_reset: Optional[tuple] = None  # [15..18] source, code, sub, minutes (None: older firmware)
    watchdog: Optional[bool] = None     # [19] bit 0, when [19] bit 7 says the fields are present
    dummy_fault_enabled: Optional[bool] = None
    current_cal_enabled: Optional[bool] = None
    gui_test_enabled: Optional[bool] = None


@dataclass
class Frame:
    kind: int
    seq: int
    body: object = None
    raw: bytes = b""
    received_at: Optional[float] = None
    received_monotonic: Optional[float] = None


def decode(frame: bytes) -> Optional[Frame]:
    """One 20-byte notification. Unknown or short frames give None."""
    if len(frame) != FRAME_LEN:
        return None
    kind, seq = frame[0], frame[1]
    if kind == 0xA3:
        a, b, c, state, error, flags = frame[2:8]
        applied, stored = struct.unpack_from("<HH", frame, 8)
        failed, lo, hi = struct.unpack_from("<HHH", frame, 14)
        body = Status((a, b, c), state, error, flags, applied, stored, frame[12], frame[13], failed, lo | (hi << 16))
    elif kind == 0xA7:
        ms, cycles, refused = struct.unpack_from("<II6xI", frame, 2)
        body = Health(ms, cycles, refused)
    elif kind == 0xA8:
        heap_free, heap_min, heap_largest, heap_blocks, heap_allocs = struct.unpack_from("<HHHHH", frame, 2)
        drops, reason, reset = struct.unpack_from("<HBxI", frame, 12)
        body = Memory(drops, reason, reset, heap_free, heap_min, heap_largest, heap_blocks, heap_allocs)
    elif kind == 0xAA:
        body = Peripheral(frame[15] & 0x0F, frame[15] >> 4)
    elif kind == 0xAB:
        active, latched, cycle = struct.unpack_from("<III", frame, 2)
        outcome, live, config, sent = frame[14:18]
        body = FaultMap(active, latched, cycle, outcome, live, config, sent, struct.unpack_from("<H", frame, 18)[0])
    elif kind == 0xA6:
        body = Ack(frame[2], frame[3], bytes(frame[4:]))
    elif kind == 0xAC:
        tag = frame[3]  # 0x80 none; 0..2 of 3; 0x50 | part of 5 (80 B); 0x60 | part of 6 (96 B)
        body = LogPart(frame[2], None if tag == 0x80 else tag & 0x0F, bytes(frame[4:]), (tag >> 4) or 3)
    elif kind == 0xAD:
        published, refused, reenabled, status, attached = struct.unpack_from("<HHHBB", frame, 2)
        drops = struct.unpack_from("<H", frame, 12)[0]
        present = bool(frame[19] & 0x80)
        body = AdvertisingStats(published, refused, reenabled, status, bool(attached), drops, frame[14],
                                tuple(frame[15:19]) if present else None,
                                bool(frame[19] & 1) if present else None,
                                bool(frame[19] & 2) if present else None,
                                bool(frame[19] & 4) if present else None,
                                bool(frame[19] & 8) if present else None)
    else:
        return Frame(kind, seq, raw=frame)
    return Frame(kind, seq, body, frame)


# ----------------------------------------------------------------------------- ACK payloads

@dataclass
class LogSummary:
    newest_seq: int
    stored: int
    depth: int
    write_failures: int
    merged: int
    tokens: int
    status: int
    pending: int

    @property
    def waiting_for_clock(self) -> bool:
        return bool(self.status & 4)

    def status_text(self) -> str:
        parts = []
        if self.status & 1:
            parts.append("a slot was unreadable at start")
        if self.status & 2:
            parts.append("last write failed")
        if self.status & 4:
            parts.append("a fault waits for the board clock")
        return ", ".join(parts) if parts else "healthy"


def log_summary(ack: Ack) -> LogSummary:
    seq, stored, depth, failures, merged, tokens, status, pending = struct.unpack_from("<IBBHHBBI", ack.extra, 0)
    if depth == 255:  # firmware 0.6.56+: the count is 16 bits, in the place of the merged ones
        stored, depth, merged = merged, LOG_DEPTH, 0
    return LogSummary(seq, stored, depth, failures, merged, tokens, status, pending)


@dataclass
class DeviceInfo:
    firmware: str
    protocol: int
    device_number: int
    cell_map: int
    config_flags: int
    reg12_config: int
    applied_crc: int
    stored_crc: int
    source: int
    afe_state: int

    @property
    def cells(self) -> int:
        return bin(self.cell_map).count("1")


def device_info(ack: Ack) -> DeviceInfo:
    major, minor, patch, protocol = ack.extra[0:4]
    number, cell_map = struct.unpack_from("<HH", ack.extra, 4)
    flags, reg12 = ack.extra[8], ack.extra[9]
    applied, stored = struct.unpack_from("<HH", ack.extra, 10)
    return DeviceInfo(f"{major}.{minor}.{patch}", protocol, number, cell_map, flags, reg12,
                      applied, stored, ack.extra[14], ack.extra[15])


# ----------------------------------------------------------------------------- fault log record

@dataclass
class LogRecord:
    seq: int
    epoch: int
    uptime_s: int
    new_faults: int
    active_faults: int
    battery_status: int
    alarm_status: int
    min_cell_mv: int
    max_cell_mv: int
    stack_10mv: int
    die_dc: int
    min_ntc_dc: int
    max_ntc_dc: int
    safety: bytes
    afe_state: int
    last_error: int
    peripheral: int
    bus_recoveries: int
    merged: int
    version: int
    flags: int
    crc: int
    crc_ok: bool = field(default=True)
    # Full snapshot records (firmware 0.6.32+); empty / None in 48-byte records.
    full: bool = False
    cells_mv: tuple = ()        # VC1..VC16 mV, None where the channel is not a cell
    ntc_dc: tuple = ()          # NTC1..NTC6, 0.1 degC (empty: not measured)
    current_ca: Optional[int] = None  # pack current, 10 mA (+ charging)
    cycle_count: int = 0              # MATLAB whole charge cycle count (96-byte records)
    clear_epoch: int = 0              # when every fault in it had cleared (0: not recorded)
    clear_max_mv: int = 0             # highest / lowest cell then (0: unknown)
    clear_min_mv: int = 0
    # One fault with only its own readings (firmware 0.6.56+).
    fault: Optional[int] = None       # its bit in the fault map
    pack_state: Optional[int] = None  # chart state then, None unknown
    afe_dc: Optional[int] = None

    @property
    def clear_only(self) -> bool:
        """A cleared fault as a record of its own: firmware up to 0.6.47."""
        return self.full and self.version == 3

    @property
    def lasted_s(self) -> Optional[int]:
        return max(self.clear_epoch - self.epoch, 0) if self.clear_epoch and self.epoch else None

    @property
    def measured(self) -> bool:
        return bool(self.flags & 1)

    @property
    def cells(self) -> list[int]:
        """Cell voltages in cell order (populated channels only)."""
        return [mv for mv in self.cells_mv if mv is not None]

    @property
    def reg2_live(self) -> int:
        return (self.flags >> 1) & 3


def crc16_ccitt(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


FULL_FMT_80 = "<IIII16H6hhHHHh3sBBBBBH"
FULL_FMT = "<IIII16H6hhHHHh3sBBBBB2xIIHH2xH"
assert struct.calcsize(FULL_FMT_80) == 80
assert struct.calcsize(FULL_FMT) == 96
CELLS = features.BOARD_CELLS  # populated cells of this pack
NTC_NAMES = ("NTC1", "NTC2", "NTC3", "NTC4", "NTC5", "NTC6")  # as on the board connector
NTC_OPEN_DC, NTC_SHORT_DC = -450, 1400  # bq76952_sm.h: at or past these a thermistor is open / shorted
NO_CELL, NO_CURRENT = 0xFFFF, -32768


def _full_record(raw: bytes, fmt_str: str = FULL_FMT) -> LogRecord:
    v = struct.unpack(fmt_str, raw)
    seq, epoch, new, active = v[0:4]
    cells = tuple(None if mv == NO_CELL else mv for mv in v[4:20])
    ntcs = v[20:26]
    current, stack, battery, alarm, die, safety, afe, error, periph, merged, fmt = v[26:37]
    if len(v) == 42:
        cycle_count, clear_epoch, clear_max, clear_min, crc = v[37:42]
    else:
        cycle_count, clear_epoch, clear_max, clear_min, crc = 0, 0, 0, 0, v[37]
    flags = fmt & 0x0F
    measured_ntc = bool(flags & 8)
    present = [mv for mv in cells if mv is not None]
    valid_ntc = [dc for dc in ntcs if NTC_OPEN_DC < dc < NTC_SHORT_DC] if measured_ntc else []
    return LogRecord(seq, epoch, 0, new, active, battery, alarm,
                     min(present) if present else 0, max(present) if present else 0, stack, die,
                     min(valid_ntc) if valid_ntc else 0, max(valid_ntc) if valid_ntc else 0,
                     safety, afe, error, periph, 0, merged, fmt >> 4, flags & 7, crc,
                     full=True, cells_mv=cells, ntc_dc=tuple(ntcs) if measured_ntc else (),
                     current_ca=None if current == NO_CURRENT else current,
                     cycle_count=cycle_count, clear_epoch=clear_epoch, clear_max_mv=clear_max, clear_min_mv=clear_min)


FAULT_FMT = "<IIHBB28sIHH"
assert struct.calcsize(FAULT_FMT) == 48
FAULT_FORMAT = 5
NO_TEMP = -32768


def _fault_record(raw: bytes) -> LogRecord:
    """Firmware 0.6.56+: one fault, and only the readings that belong to it."""
    seq, epoch, cycle, fault, info, snap, clear_epoch, _, crc = struct.unpack(FAULT_FMT, raw)
    cells, ntcs, current, die = (), (), None, None
    if fault in SNAP_CURRENT:
        value = struct.unpack_from("<i", snap)[0]
        current = None if value == -2**31 else round(value / 10)
    elif fault in SNAP_TEMP:
        ntcs = tuple(dc for dc in struct.unpack_from("<6h", snap) if dc != NO_TEMP)
    elif fault in SNAP_AFE:
        value = struct.unpack_from("<h", snap)[0]
        die = None if value == NO_TEMP else value
    else:
        cells = tuple(mv for mv in struct.unpack("<14H", snap) if mv != NO_CELL)
    real = [dc for dc in ntcs if NTC_OPEN_DC < dc < NTC_SHORT_DC]
    state = info & 0x0F
    return LogRecord(seq, epoch, 0, 1 << fault, 0, 0, 0, min(cells, default=0), max(cells, default=0), 0, die or 0,
                     min(real, default=0), max(real, default=0), bytes(3), 0, 0, 0, 0, 0, FAULT_FORMAT, 0, crc,
                     crc_ok=crc16_ccitt(raw[:46]) == crc, full=True, cells_mv=cells, ntc_dc=ntcs, current_ca=current,
                     cycle_count=cycle, clear_epoch=clear_epoch, fault=fault,
                     pack_state=None if state == 15 else state, afe_dc=die)


def log_record(raw: bytes) -> LogRecord:
    """A 48-byte, 80-byte, or 96-byte fault log record (formats 1 V1, 2 occurred, 3 cleared, 5 one fault)."""
    if len(raw) == 48 and raw[11] >> 4 == FAULT_FORMAT and raw[44] == 0:  # V1 has its version, 1, in byte 44
        return _fault_record(raw)
    if len(raw) == 48:
        record = LogRecord(*struct.unpack(LOG_FMT, raw))
        record.crc_ok = crc16_ccitt(raw[:46]) == record.crc
        return record
    if len(raw) not in (80, 96):
        raise ValueError("a fault log record is 48, 80, or 96 bytes")
    crc_off = len(raw) - 2
    outer_ok = crc16_ccitt(raw[:crc_off]) == struct.unpack_from("<H", raw, crc_off)[0]
    if raw[77] >> 4 == 1:
        record = log_record(raw[:48])
        record.crc_ok = record.crc_ok and outer_ok
        return record
    record = _full_record(raw, FULL_FMT if len(raw) == 96 else FULL_FMT_80)
    record.crc_ok = outer_ok and (raw[77] >> 4 in (2, 3))
    return record


class LogAssembler:
    """Collects the 0xAC parts of one record (3, 5, or 6); rejects mixed or missing parts."""

    def __init__(self, age: int):
        self.age = age
        self.parts: dict[int, bytes] = {}
        self.missing = False
        self.total = 3

    def add(self, part: LogPart) -> bool:
        """True when finished (complete or reported missing)."""
        if part.age != self.age & 0xFF:
            return False
        if part.part is None:
            self.missing = True
            return True
        if part.total not in (3, 5, 6) or (self.parts and part.total != self.total):
            return False
        self.total = part.total
        if 0 <= part.part < part.total:
            self.parts[part.part] = part.data
        return len(self.parts) == self.total

    def record(self) -> Optional[LogRecord]:
        if self.missing or len(self.parts) != self.total:
            return None
        return log_record(b"".join(self.parts[i] for i in range(self.total)))


# ----------------------------------------------------------------------------- advertising

@dataclass
class AdvertSummary:
    state: int
    fault: bool
    reg2_on: bool
    afe_down: bool
    measured: bool
    soc: Optional[int]
    stack_v: float
    min_cell_mv: int
    max_cell_mv: int
    faults: int
    peripheral: int
    build: Optional[int] = None        # format 3+: 1 voltage build, 2 current build; None on format 2
    button: bool = field(default=False, kw_only=True)  # wkButtonFlag: SW1 pressed in the last 5 s
    product_id: Optional[int] = None   # format 4+: 1 IBIS, 2 Falcon, 3 Merlin
    capacity_mah: Optional[int] = None # format 5+: pack capacity in mAh ((bytes 18..19 LE) * 10)
    current_ma: Optional[int] = None   # bytes 5..6 x 10 mA; None = not measured (0x8000)
    cold_c: Optional[int] = None       # byte 7 coldest NTC, whole degC; None = unknown (0x80)
    hot_c: Optional[int] = None        # byte 8 hottest NTC


BUILD_VARIANTS = {1: "voltage build", 2: "current build"}
PRODUCT_IDS = {1: "IBIS", 2: "Falcon", 3: "Merlin"}


def advert(manufacturer_data: dict[int, bytes]) -> Optional[AdvertSummary]:
    """The board's manufacturer record (bms_advertise.h, format 2, 3, 4, or 5), or None."""
    data = manufacturer_data.get(COMPANY_ID)
    if data is None or (len(data), data[0]) not in ((16, 2), (17, 3), (18, 4), (20, 5)):
        return None
    flags = data[1]
    stack, current, cold, hot, low, high, faults, peripheral = struct.unpack_from("<HhbbHHHB", data, 3)
    capacity_mah = (struct.unpack_from("<H", data, 18)[0] * 10) if data[0] >= 5 else None
    return AdvertSummary(flags & 0x0F, bool(flags & 0x10), bool(flags & 0x20), bool(flags & 0x40),
                         bool(flags & 0x80), None if data[2] == 0xFF else data[2], stack / 100,
                         low, high, faults, peripheral,
                         data[16] & 0x7F if data[0] >= 3 else None,
                         data[17] if data[0] >= 4 else None,
                         capacity_mah,
                         None if current == -0x8000 else current * 10,
                         None if cold == -0x80 else cold,
                         None if hot == -0x80 else hot,
                         button=data[0] >= 3 and bool(data[16] & 0x80))


# ----------------------------------------------------------------------------- configuration record (bms_config.h)

CFG_STATES = {0: "No staged change", 1: "Editing", 2: "Waiting for Configuration confirmation"}
CFG_RESULTS = {0: "none", 1: "confirmed and stored", 2: "expired (no Configuration confirmation; is the BMS in Standby?)", 3: "discarded",
               4: "NV write failed (live record unchanged)", 5: "refused: record does not validate"}

# (id, name, struct format of one element, count); order = BmsConfig_Field.
CFG_FIELDS = [
    (0, "chemistry", "s", 11), (1, "cellCount", "B", 1), (2, "capacityMah", "H", 1),
    (3, "maxChargeCurrentMa", "I", 1), (4, "maxDischargeCurrentMa", "I", 1), (5, "balStartMv", "H", 1),
    (6, "balStopMv", "H", 1), (7, "balMarginMv", "H", 1), (8, "balMinCellMv", "H", 1),
    (9, "storageMv", "H", 1), (10, "autoStorageMinutes", "I", 1), (11, "lvl1LandingDv", "H", 1),
    (12, "lvl2LandingDv", "H", 1), (13, "deviceName", "s", 21), (14, "batteryId", "s", 14),
    (15, "password", "s", 11), (16, "cellOffsetMv", "h", 14), (17, "packOffsetMv", "h", 1),
    (18, "shuntUohmX10", "H", 1), (19, "currentCalClampMa", "i", 1), (20, "currentCalAfeMa", "i", 1),
    (21, "ntcNominalR", "H", 6), (22, "ntcOffsetC", "b", 6), (23, "ntcEnabledMask", "B", 1),
    (24, "cellIrMilliOhm", "H", 1),
    (25, "activeStartMv", "B", 1), (26, "activeStopMv", "B", 1), (27, "passiveStopMv", "B", 1),
    (28, "protRecoveryMs", "H", 1), (29, "otDelayMs", "H", 1),
    (30, "covWarnMv", "H", 1), (31, "cuvWarnMv", "H", 1),
    (32, "otWarnDc", "h", 1), (33, "utWarnDc", "h", 1),
    (34, "povWarn10mV", "H", 1), (35, "puvWarn10mV", "H", 1),
    (36, "warnDetectMs", "H", 1), (37, "warnRecoveryMs", "H", 1),
    (38, "flightLogEnabled", "B", 1), (39, "buildMode", "B", 1),
]
CFG_FMT_V2 = "<IIIii8H14hhH6HH6bBB11s21s14s11s5s"
CFG_FMT_V3 = "<IIIii8H14hhH6HH6bBB11s21s14s11s3B2H2x"
CFG_FMT = "<IIIii8H14hhH6HH6bBB11s21s14s11s3B4H2h4H2B"
CFG_NAMES = ["maxChargeCurrentMa", "maxDischargeCurrentMa", "autoStorageMinutes", "currentCalClampMa",
             "currentCalAfeMa", "capacityMah", "balStartMv", "balStopMv", "balMarginMv", "balMinCellMv",
             "storageMv", "lvl1LandingDv", "lvl2LandingDv"]
assert struct.calcsize(CFG_FMT_V2) == 152 and struct.calcsize(CFG_FMT_V3) == 156 and struct.calcsize(CFG_FMT) == 172


def config_record(raw: bytes) -> dict:
    """The 152-, 156-, or 172-byte record (0xAE parts joined) as a dict."""
    if len(raw) not in (152, 156, 172):
        raise ValueError("the configuration record must be 152, 156, or 172 bytes")
    fmt = CFG_FMT if len(raw) == 172 else (CFG_FMT_V3 if len(raw) == 156 else CFG_FMT_V2)
    v = struct.unpack(fmt, raw)
    out = dict(zip(CFG_NAMES, v[:13]))
    out["cellOffsetMv"] = list(v[13:27])
    out["packOffsetMv"], out["shuntUohmX10"] = v[27], v[28]
    out["ntcNominalR"] = list(v[29:35])
    out["cellIrMilliOhm"] = v[35]
    out["ntcOffsetC"] = list(v[36:42])
    out["ntcEnabledMask"], out["cellCount"] = v[42], v[43]
    for name, raw_text in zip(("chemistry", "deviceName", "batteryId", "password"), v[44:48]):
        out[name] = raw_text.split(b"\0", 1)[0].decode("ascii", "replace")
    if len(raw) == 172:
        (out["activeStartMv"], out["activeStopMv"], out["passiveStopMv"], out["protRecoveryMs"], out["otDelayMs"],
         out["covWarnMv"], out["cuvWarnMv"], out["otWarnDc"], out["utWarnDc"], out["povWarn10mV"],
         out["puvWarn10mV"], out["warnDetectMs"], out["warnRecoveryMs"],
         out["flightLogEnabled"], out["buildMode"]) = v[48:]
    elif len(raw) == 156:
        out["activeStartMv"], out["activeStopMv"], out["passiveStopMv"], out["protRecoveryMs"], out["otDelayMs"] = v[48:]
    else:
        out["activeStartMv"], out["activeStopMv"], out["passiveStopMv"] = v[48][:3]
    return out


def config_write(field: int, value, index: int = 0) -> list[bytes]:
    """0x19 command(s) for one field: numbers one element, text in 16-byte chunks."""
    entry = next((f for f in CFG_FIELDS if f[0] == field), None)
    if entry is None:
        raise ValueError("unknown configuration field")
    if field == 23 and not 1 <= value <= len(NTC_NAMES):
        raise ValueError("Enter the number of active NTCs from 1 to 6.")
    _, _, fmt, count = entry
    if fmt == "s":
        data = value.encode("ascii")
        if not 1 <= len(data) <= count - 1:
            raise ValueError(f"text is 1..{count - 1} characters")
        return [bytes((CMD_CFG_WRITE, field, offset, len(chunk))) + chunk
                for offset, chunk in ((o, data[o:o + 16]) for o in range(0, len(data), 16))]
    if not 0 <= index < count:
        raise ValueError("element index out of range")
    data = struct.pack("<" + fmt, value)
    return [bytes((CMD_CFG_WRITE, field, index, len(data))) + data]


def config_submit() -> bytes:
    return command(CMD_CFG_COMMIT, 1)


def config_discard() -> bytes:
    return command(CMD_CFG_COMMIT, 0)


@dataclass
class ConfigStatus:
    state: int
    result: int
    source: int
    seconds_left: int
    sequence: int
    crc: int
    size: int
    parts: int
    has_password: bool
    shunt_cal_enabled: bool
    version: int


def config_status(ack: Ack) -> ConfigStatus:
    state, result, source, left, seq, crc, size, parts, pw, shunt, version = struct.unpack_from("<BBBBIHHBBBB", ack.extra, 0)
    return ConfigStatus(state, result, source, left, seq, crc, size, parts, bool(pw), bool(shunt), version)


@dataclass
class PackCal:            # 0xA6 answer to 0x22
    state: int
    gain: int             # saved AFE Pack Gain, 0 = factory trim
    staged_gain: int
    used_gain: int        # what the AFE answers with, 0 = it does not tell
    counts: int           # mean raw PACK counts of the last measurement
    pack_mv: int


def pack_cal_start(meter_mv: int) -> bytes:
    """Measure PACK and stage the AFE gain that makes it read the meter value."""
    if not 1 <= meter_mv <= 0xFFFF:
        raise ValueError("Pack voltage must be between 0.001 and 65.535 V.")
    return command(CMD_PACK_CAL, 1, meter_mv & 0xFF, meter_mv >> 8)


def pack_cal_factory() -> bytes:
    return command(CMD_PACK_CAL, 2)


def pack_cal_status(ack: Ack) -> PackCal:
    return PackCal(*struct.unpack_from("<BHHHHI", ack.extra, 0))


@dataclass
class CurrentCal:         # 0xA6 answer to 0x23
    state: int            # 0 idle, 1 staged, 2 saved, 3 NVM write failed
    count: int            # points in use
    capacity: int
    bad_point: int        # point the last fit refused, 0xFF none
    shunt_x10: int
    staged_shunt_x10: int


def current_cal_point(index: int, bms_a: float, meter_a: float) -> bytes:
    """One point in A, + charging and - discharging."""
    return command(CMD_CUR_CAL, 1, index) + struct.pack("<hh", round(bms_a * 100), round(meter_a * 100))


def current_cal_fit(count: int) -> bytes:
    return command(CMD_CUR_CAL, 2, count)


def current_cal_clear() -> bytes:
    return command(CMD_CUR_CAL, 3)


def current_cal_status(ack: Ack) -> CurrentCal:
    return CurrentCal(*struct.unpack_from("<4BHH", ack.extra, 0))


def custom_ocv_write_commands(points_mv: list[int] | tuple[int, ...]) -> list[bytes]:
    """Build 3 chunked 0x20 write frames for a 21-point OCV table (5% steps, 0..100%)."""
    if len(points_mv) != 21:
        raise ValueError("custom OCV table must have 21 millivolt points")
    for idx, mv in enumerate(points_mv):
        if not (2000 <= int(mv) <= 4600):
            raise ValueError(f"point {idx} out of 2000..4600 mV range")
        if idx > 0 and int(mv) <= int(points_mv[idx - 1]):
            raise ValueError("custom OCV voltages must be strictly ascending")
    pages = ((0, points_mv[0:8]), (1, points_mv[8:16]), (2, points_mv[16:21]))
    cmds: list[bytes] = []
    for page, chunk in pages:
        header = bytes((CMD_CUSTOM_OCV, page, len(chunk), 0))
        payload = struct.pack(f"<{len(chunk)}H", *(int(v) for v in chunk))
        cmds.append(header + payload)
    return cmds


def custom_ocv_save_command() -> bytes:
    """Persist previously written 21-point custom OCV curve into NVM."""
    return command(CMD_CUSTOM_OCV, 0x03)


def custom_ocv_read_command() -> bytes:
    """Request readback of the saved 21-point custom OCV curve (3 x 0xB6 frames)."""
    return command(CMD_CUSTOM_OCV, 0x10)


def decode_custom_ocv_page(raw: bytes) -> tuple[int, list[int]]:
    """Decode one 20-byte 0xB6 frame -> (page_index, voltages_mv)."""
    if len(raw) < 20 or raw[0] != FRAME_CUSTOM_OCV:
        raise ValueError("expected 20-byte 0xB6 frame")
    page = raw[2]
    count = raw[3]
    expected = 5 if page == 2 else 8
    if page > 2 or count != expected:
        raise ValueError(f"unexpected custom OCV page={page} count={count}")
    return page, list(struct.unpack_from(f"<{count}H", raw, 4))
