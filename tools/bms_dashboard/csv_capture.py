"""Two recordings of the telemetry.

CsvCapture: a snapshot at every notification (everything known then; cells repeat until the next set).
CellLog: one row for each complete set of cells, once, with the time that set arrived.
"""
import csv
from dataclasses import asdict, fields
from datetime import datetime, timezone
import json

from . import protocol as p


# First after time and frame type, so they are easy to find: cells, then the current.
# cc3_ma is the AFE's CC3 reading (DASTATUS5, ~1 s); cc3_counts its raw coulomb counter
# counts, cc3_shunt_uv those counts across the shunt (29.56 nV each), and cc3_counts_ma
# that voltage over shunt_uohm, with no AFE gain.
CELL_FIELDS = tuple(f"cell_{n}_mv" for n in range(1, p.CELLS + 1))
CURRENT_FIELDS = "cc3_ma cc3_counts cc3_shunt_uv cc3_counts_ma shunt_uohm currents_age".split()
LIVE_FIELDS = (
    "cell_set_seq die_c battery_status alarm_status afe_sleep "
    "matlab_cycle_count matlab_capacity_sum matlab_cycle_state matlab_cycle_valid "
    "matlab_cycle_afe_cycle "
    "afe_max_mv afe_min_mv afe_delta_mv afe_stack_mv cell_stats_cycle cell_delta_valid cell_skew_corrected "
    "soc battery_state chart_label model_ready model_cycle usage_seconds "
    "otp_mode otp_outcome otp_battery_status otp_reg0_before otp_reg12_before otp_reg0_after otp_reg12_after "
    "otp_check otp_write otp_flags uptime_ms cycles partial_cycles partial_ah dio23 notify_failures usage_status "
    "drops disconnect_reason reset_register epoch thermistors peripheral_faults ntc_mask ntc_cycle"
).split()
NTC_PINS = p.NTC_NAMES
BODY_TYPES = (p.Status, p.Memory, p.Peripheral, p.FaultMap, p.AdvertisingStats)


class CsvCapture:
    def __init__(self, file):
        self.file = file
        names = ["received_utc", "device", "event", "frame_type", "frame_seq", "pack_mv", *CELL_FIELDS,
                 *CURRENT_FIELDS, "raw_hex", *LIVE_FIELDS]
        names.extend(f"{pin}_deci_c" for pin in NTC_PINS)
        for cls in BODY_TYPES:
            names.extend(f"{cls.__name__}_{f.name}" for f in fields(cls))
        self.writer = csv.DictWriter(file, fieldnames=[*names, "details_json"])
        self.writer.writeheader()
        self.file.flush()

    def write(self, device, event, values, details=None, frame=None):
        when = frame.received_at if frame else None
        stamp = datetime.now(timezone.utc) if when is None else datetime.fromtimestamp(when, timezone.utc)
        row = dict(values, received_utc=stamp.isoformat(timespec="milliseconds"), device=device, event=event)
        if frame:
            row.update(frame_type=f"0x{frame.kind:02X}", frame_seq=frame.seq, raw_hex=frame.raw.hex())
            if frame.body is not None:
                details = asdict(frame.body)
        if details is not None:
            row["details_json"] = json.dumps(details, default=bytes.hex, ensure_ascii=False)
        self.writer.writerow(row)
        self.file.flush()

    @staticmethod
    def snapshot(live, bodies):
        values = {key: live.state[key] for key in (*CURRENT_FIELDS, *LIVE_FIELDS) if key in live.state}
        values.update(live.published_cells)
        values.update(live.state.get("ntc_raw", {}))
        for body in bodies:
            if body is not None:
                values.update({f"{type(body).__name__}_{k}": v for k, v in asdict(body).items()})
        return values


class CellLog:
    """Cell voltages as the board sent them, for analysis: no repeated and no mixed rows.

    The board sends a set in three frames with one sequence number; only a set that arrived whole is
    written. ``received_utc`` is when its first frame came. ``missed_sets`` counts the sets lost over
    the air since the row before (0: none). An open wire (0 mV) leaves the cell empty. The voltages
    are the board's own telemetry values: the median of its last 3 readings, 0.3 s.
    """
    FIELDS = ("received_utc", "device", "set_seq", "missed_sets", *CELL_FIELDS, "min_mv", "max_mv", "spread_mv",
              "lowest_cell", "highest_cell", "sum_mv", "pack_mv", "stack_mv", "current_ma", "state", "soc",
              "bleeding_cells", "die_c", *(f"{pin}_c" for pin in p.NTC_NAMES))

    def __init__(self, file):
        self.file = file
        self.last = None
        self.writer = csv.DictWriter(file, fieldnames=self.FIELDS)
        self.writer.writeheader()
        self.file.flush()

    def write(self, device, received_at, live):
        s, sequence = live.state, live.last_sequence
        cells = list(s["cells"][:p.CELLS])
        used = [mv for mv in cells if mv]
        stamp = datetime.fromtimestamp(received_at, timezone.utc)
        row = {f"cell_{i}_mv": mv or None for i, mv in enumerate(cells, 1)}
        row.update(received_utc=stamp.isoformat(timespec="milliseconds"), device=device, set_seq=sequence,
                   missed_sets=None if self.last is None else (sequence - self.last - 1) % 256,
                   pack_mv=s.get("stack_mv"), stack_mv=s.get("afe_stack_mv"), current_ma=s.get("cc3_ma"),
                   state=s.get("chart_label"), soc=s.get("soc"), die_c=s.get("die_c"),
                   bleeding_cells=" ".join(str(n) for n in sorted(live.bleeding)))
        if used:
            row.update(min_mv=min(used), max_mv=max(used), spread_mv=max(used) - min(used),
                       lowest_cell=cells.index(min(used)) + 1, highest_cell=cells.index(max(used)) + 1)
            if len(used) == len(cells):  # a sum with a cell missing is no pack voltage
                row["sum_mv"] = sum(used)
        mask, raw = s.get("ntc_mask", 0), s.get("ntc_raw", {})
        for i, pin in enumerate(p.NTC_NAMES):
            dc = raw.get(f"{pin}_deci_c")
            if dc is not None and mask & (1 << i) and p.NTC_OPEN_DC < dc < p.NTC_SHORT_DC:
                row[f"{pin}_c"] = dc / 10
        self.last = sequence
        self.writer.writerow(row)
        self.file.flush()
