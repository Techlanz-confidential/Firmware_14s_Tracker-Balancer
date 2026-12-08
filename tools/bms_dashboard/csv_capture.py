"""CSV snapshots at notification rate. frame_type and sequence identify each update."""
import csv
from dataclasses import asdict, fields
from datetime import datetime, timezone
import json

from . import protocol as p


# First after time and frame type, so they are easy to find: cells, then every current.
# cc*_ma are the AFE's own readings (CC2 every cycle, CC1/CC3 from DASTATUS5 ~1 s);
# cc*_counts are raw coulomb counter counts, cc*_shunt_uv those counts across the shunt
# (29.56 nV each), and cc*_counts_ma that voltage over shunt_uohm, with no AFE gain.
CELL_FIELDS = tuple(f"cell_{n}_mv" for n in range(1, 15))
CURRENT_FIELDS = (
    "cc2_ma cc3_ma cc1_ma cc2_counts cc3_counts cc2_shunt_uv cc3_shunt_uv cc2_counts_ma cc3_counts_ma "
    "shunt_uohm currents_age"
).split()
LIVE_FIELDS = (
    "cell_set_seq die_c battery_status alarm_status afe_sleep "
    "matlab_cycle_count matlab_capacity_sum matlab_cycle_state matlab_cycle_valid "
    "matlab_cycle_afe_cycle "
    "afe_max_mv afe_min_mv afe_delta_mv afe_cell_sum_mv cell_stats_cycle cell_delta_valid "
    "soc battery_state chart_label model_ready model_cycle usage_seconds "
    "otp_mode otp_outcome otp_battery_status otp_reg0_before otp_reg12_before otp_reg0_after otp_reg12_after "
    "otp_check otp_write otp_flags uptime_ms cycles partial_cycles dio23 notify_failures usage_status "
    "drops disconnect_reason reset_register epoch thermistors peripheral_faults ntc_mask ntc_cycle"
).split()
NTC_PINS = ("TS1", "TS2", "TS3", "CFETOFF", "DFETOFF", "DCHG")
BODY_TYPES = (p.Status, p.Peripheral, p.FaultMap, p.AdvertisingStats)


class CsvCapture:
    def __init__(self, file):
        self.file = file
        names = ["received_utc", "device", "event", "frame_type", "frame_seq", "stack_mv", *CELL_FIELDS,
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
