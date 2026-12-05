"""CSV snapshots at notification rate. frame_type and sequence identify each update."""
import csv
from dataclasses import asdict, fields
from datetime import datetime, timezone
import json

from . import protocol as p


LIVE_FIELDS = (
    "cell_set_seq stack_mv die_c battery_status alarm_status afe_sleep "
    "mean_cell_v soc_input_v chart_input_v chart_slope_v_s model_interval_ms model_sample_valid "
    "model_steps_24 model_steps matlab_cycle_count matlab_capacity_sum matlab_cycle_state matlab_cycle_valid "
    "matlab_cycle_afe_cycle input_seq input_chart_state input_ready last_charge_exit "
    "afe_max_mv afe_min_mv afe_delta_mv afe_cell_sum_mv cell_stats_cycle cell_delta_valid "
    "soc estimator battery_state chart_label model_ready model_cycle alert_edges button_seconds usage_seconds "
    "otp_mode otp_outcome otp_battery_status otp_reg0_before otp_reg12_before otp_reg0_after otp_reg12_after "
    "otp_check otp_write otp_flags uptime_ms cycles peak_us partial_cycles cc2_ma dio23 notify_failures usage_status heap_free heap_min stack_min "
    "drops disconnect_reason reset_register epoch thermistors peripheral_faults ntc_mask ntc_cycle"
).split()
NTC_PINS = ("TS1", "TS2", "TS3", "CFETOFF", "DFETOFF", "DCHG")
BODY_TYPES = (p.Status, p.Peripheral, p.FaultMap, p.AdvertisingStats)


class CsvCapture:
    def __init__(self, file):
        self.file = file
        names = ["received_utc", "device", "event", "frame_type", "frame_seq", "raw_hex", *LIVE_FIELDS]
        names.extend(f"cell_{n}_mv" for n in range(1, 15))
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
        values = {key: live.state[key] for key in LIVE_FIELDS if key in live.state}
        values.update(live.published_cells)
        values.update(live.state.get("ntc_raw", {}))
        for body in bodies:
            if body is not None:
                values.update({f"{type(body).__name__}_{k}": v for k, v in asdict(body).items()})
        return values
