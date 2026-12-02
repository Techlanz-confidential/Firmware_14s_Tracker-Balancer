"""Compact BMS telemetry protocol (firmware bms/bms_telemetry.h), faults and recovery subset.

Pure functions and dataclasses only: no BLE, no UI, so everything here is unit tested.
"""
from __future__ import annotations

import struct
from dataclasses import dataclass, field
from typing import Optional

SERVICE_UUID = "0000fff0-0000-1000-8000-00805f9b34fb"
CMD_UUID = "0000fff3-0000-1000-8000-00805f9b34fb"
DATA_UUID = "0000fff4-0000-1000-8000-00805f9b34fb"
COMPANY_ID = 0xFFFF
FRAME_LEN = 20
PROTOCOL = 2

# Commands (bms_telemetry.h). Each is four bytes; the ACK frame 0xA6 answers it.
CMD_READ_THRESHOLDS = 0x10
CMD_REG2 = 0x15
CMD_FAULT_LOG = 0x16
CMD_INFO = 0x17
LOG_SUMMARY_ONLY = 0xFF
LOG_DEPTH = 32

ACK_RESULTS = {0: "ok", 1: "bad length", 2: "bad field id", 3: "out of range",
               4: "NVM write failed", 5: "unknown command"}

AFE_STATES = {0: "Idle", 1: "Probing", 2: "Writing settings", 3: "Verifying settings",
              4: "Measuring", 5: "Waiting for I2C recovery", 6: "Backing off after a failed step",
              7: "Disabling AFE sleep", 8: "Switching REG2"}
AFE_ERRORS = {0: "none", 1: "NACK", 2: "timeout", 3: "bus error", 4: "wrong device / not ready",
              5: "subcommand not echoed", 6: "checksum", 7: "CONFIG_UPDATE stuck",
              8: "setting read back different", 9: "sealed", 10: "I2C driver would not open"}
THRESHOLD_SOURCES = {0: "none", 1: "NVM", 2: "defaults", 3: "defaults (NOT stored)"}

# AFE fault map, production bit numbering (bq76952_sm.c Afe_UpdateFaultMap).
FAULT_BITS = {0: "Cell overvoltage", 1: "Cell undervoltage", 8: "AFE die overtemperature",
              9: "AFE host watchdog", 10: "VREF fault", 11: "VSS fault",
              12: "Thermistor protection", 13: "Open-wire indication", 14: "AFE sealed",
              15: "AFE power-on reset", 28: "Permanent failure", 31: "I2C driver reopened"}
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


# ----------------------------------------------------------------------------- commands

def command(cmd: int, a: int = 0, b: int = 0, c: int = 0) -> bytes:
    for value in (cmd, a, b, c):
        if not 0 <= value <= 0xFF:
            raise ValueError("command bytes are 0..255")
    return bytes((cmd, a, b, c))


def reg2_command(on: bool) -> bytes:
    return command(CMD_REG2, 1 if on else 0)


def log_command(age: int) -> bytes:
    if age != LOG_SUMMARY_ONLY and not 0 <= age < LOG_DEPTH:
        raise ValueError("fault log age is 0..31 or 0xFF")
    return command(CMD_FAULT_LOG, age)


def info_command() -> bytes:
    return command(CMD_INFO)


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
    peak_swi_us: int
    notify_failures: int


@dataclass
class Memory:            # 0xA8
    heap_free: int
    heap_min: int
    stack_min: int
    disconnects: int
    last_reason: int
    reset_reason: int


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
    part: int            # 0..2, or None when the record is missing
    data: bytes


@dataclass
class AdvertisingStats:  # 0xAD
    published: int
    refused: int
    reenabled: int
    last_status: int
    attached: bool


@dataclass
class Frame:
    kind: int
    seq: int
    body: object = None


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
        ms, cycles, peak, _sim, refused = struct.unpack_from("<IIIHI", frame, 2)
        body = Health(ms, cycles, peak, refused)
    elif kind == 0xA8:
        free, low, stack, drops, reason, _usage, reset = struct.unpack_from("<IIHHBBI", frame, 2)
        body = Memory(free, low, stack, drops, reason, reset)
    elif kind == 0xAA:
        body = Peripheral(frame[15] & 0x0F, frame[15] >> 4)
    elif kind == 0xAB:
        active, latched, cycle = struct.unpack_from("<III", frame, 2)
        outcome, live, config, sent = frame[14:18]
        body = FaultMap(active, latched, cycle, outcome, live, config, sent, struct.unpack_from("<H", frame, 18)[0])
    elif kind == 0xA6:
        body = Ack(frame[2], frame[3], bytes(frame[4:]))
    elif kind == 0xAC:
        body = LogPart(frame[2], None if frame[3] == 0x80 else frame[3], bytes(frame[4:]))
    elif kind == 0xAD:
        published, refused, reenabled, status, attached = struct.unpack_from("<HHHBB", frame, 2)
        body = AdvertisingStats(published, refused, reenabled, status, bool(attached))
    else:
        return Frame(kind, seq)
    return Frame(kind, seq, body)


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

    def status_text(self) -> str:
        parts = []
        if self.status & 1:
            parts.append("a slot was unreadable at start")
        if self.status & 2:
            parts.append("last write failed")
        return ", ".join(parts) if parts else "healthy"


def log_summary(ack: Ack) -> LogSummary:
    seq, stored, depth, failures, merged, tokens, status, pending = struct.unpack_from("<IBBHHBBI", ack.extra, 0)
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

    @property
    def measured(self) -> bool:
        return bool(self.flags & 1)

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


def log_record(raw: bytes) -> LogRecord:
    if len(raw) != 48:
        raise ValueError("a fault log record is 48 bytes")
    values = struct.unpack(LOG_FMT, raw)
    record = LogRecord(*values)
    record.crc_ok = crc16_ccitt(raw[:46]) == record.crc
    return record


class LogAssembler:
    """Collects the three 0xAC parts of one record; rejects mixed or missing parts."""

    def __init__(self, age: int):
        self.age = age
        self.parts: dict[int, bytes] = {}
        self.missing = False

    def add(self, part: LogPart) -> bool:
        """True when finished (complete or reported missing)."""
        if part.age != self.age:
            return False
        if part.part is None:
            self.missing = True
            return True
        if part.part in (0, 1, 2):
            self.parts[part.part] = part.data
        return len(self.parts) == 3

    def record(self) -> Optional[LogRecord]:
        if self.missing or len(self.parts) != 3:
            return None
        return log_record(self.parts[0] + self.parts[1] + self.parts[2])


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


def advert(manufacturer_data: dict[int, bytes]) -> Optional[AdvertSummary]:
    """The board's manufacturer record (bms_advertise.h, format 2), or None."""
    data = manufacturer_data.get(COMPANY_ID)
    if data is None or len(data) != 16 or data[0] != 2:
        return None
    flags = data[1]
    stack, _current, _cold, _hot, low, high, faults, peripheral = struct.unpack_from("<HhbbHHHB", data, 3)
    return AdvertSummary(flags & 0x0F, bool(flags & 0x10), bool(flags & 0x20), bool(flags & 0x40),
                         bool(flags & 0x80), None if data[2] == 0xFF else data[2], stack / 100,
                         low, high, faults, peripheral)
