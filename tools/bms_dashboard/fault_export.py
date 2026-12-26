"""Fault log export to an Excel workbook (.xlsx, openpyxl).

One row per fault, newest first: when it rose and cleared, the cycle, the pack state and the readings
that belong to that fault (firmware 0.6.56+). Records of older firmware hold the whole pack as it was
then: every cell voltage, every thermistor, current, stack, AFE status. Records copied
from firmware up to 0.6.31 carry only min/max cell and thermistor; their cell columns
stay empty and the "Record" column says so.
"""
from __future__ import annotations

import os
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Iterable, Optional

from . import protocol as p
from .live import CHART_STATES

HEADER_FILL = "1F2937"
FAULT_FILL = "FDE2E1"
STALE_FILL = "FFF4CE"


def default_path(device: str = "") -> Path:
    """Documents/BMS fault logs/fault_log_<device>_<time>.xlsx"""
    safe = "".join(ch if ch.isalnum() or ch in "-_" else "_" for ch in device).strip("_") or "board"
    stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    return Path.home() / "Documents" / "BMS fault logs" / f"fault_log_{safe}_{stamp}.xlsx"


def _when(epoch: int) -> Optional[datetime]:
    if not epoch:
        return None
    # Excel has no time zones: local wall-clock time of this PC.
    return datetime.fromtimestamp(epoch, timezone.utc).astimezone().replace(tzinfo=None)


def _ntc_text(dc: int):
    if dc <= p.NTC_OPEN_DC:
        return "open"
    if dc >= p.NTC_SHORT_DC:
        return "short"
    return dc / 10


def export_fault_log(records: Iterable[p.LogRecord], path: Path,
                     summary: Optional[p.LogSummary] = None,
                     info: Optional[p.DeviceInfo] = None, device: str = "") -> Path:
    """Write the workbook to @p path (folders created) and return the path."""
    from openpyxl import Workbook
    from openpyxl.styles import Alignment, Font, PatternFill
    from openpyxl.utils import get_column_letter

    rows = sorted(records, key=lambda r: r.seq, reverse=True)
    max_cells = max([len(r.cells) for r in rows if r.full] + [0])

    book = Workbook()
    sheet = book.active
    sheet.title = "Fault log"
    headers = (["#", "When (local)", "Time", "Record", "New faults", "Active then", "Pack state", "Cycle",
                "Cleared (local)", "Lasted s", "Max cell at clear V", "Min cell at clear V"]
               + [f"Cell {i + 1} V" for i in range(max_cells)]
               + ["Min cell V", "Max cell V", "Spread mV", "Pack V", "Current A"]
               + [f"{name} °C" for name in p.NTC_NAMES]
               + ["Min NTC °C", "Max NTC °C", "AFE die °C", "Battery status", "Alarm status",
                  "Safety A", "Safety B", "Safety C", "AFE state", "AFE error", "Board faults", "REG2",
                  "Uptime s", "CRC"])
    sheet.append(headers)
    for column in range(1, len(headers) + 1):
        cell = sheet.cell(row=1, column=column)
        cell.font = Font(bold=True, color="FFFFFF")
        cell.fill = PatternFill("solid", fgColor=HEADER_FILL)
        cell.alignment = Alignment(wrap_text=True, vertical="center")

    for record in rows:
        when = _when(record.epoch)
        single = record.fault is not None  # firmware 0.6.56+: only the readings of this fault
        kind = "one fault" if single else "cleared (older firmware)" if record.clear_only else "full snapshot"
        measured = record.measured
        cells = record.cells if record.full else []
        values = [record.seq, when,
                  "board clock" if when else "clock was not set",
                  kind if record.full else "older firmware: min/max only",
                  p.describe_mask(record.new_faults), "" if single else p.describe_mask(record.active_faults),
                  CHART_STATES.get(record.pack_state, "unknown") if single else None, record.cycle_count or None,
                  _when(record.clear_epoch), record.lasted_s,
                  record.clear_max_mv / 1000 or None, record.clear_min_mv / 1000 or None]
        values += [mv / 1000 for mv in cells] + [None] * (max_cells - len(cells))
        has_cells = measured or (single and bool(cells))
        values += [record.min_cell_mv / 1000 if has_cells else None,
                   record.max_cell_mv / 1000 if has_cells else None,
                   record.max_cell_mv - record.min_cell_mv if has_cells else None,
                   record.stack_10mv / 100 if measured else None,
                   record.current_ca / 100 if record.current_ca is not None else None]
        ntcs = list(record.ntc_dc) if record.full else []
        values += [_ntc_text(dc) for dc in ntcs] + [None] * (len(p.NTC_NAMES) - len(ntcs))
        has_ntc = bool(ntcs) or (not record.full and measured and (record.min_ntc_dc or record.max_ntc_dc))
        values += [record.min_ntc_dc / 10 if has_ntc else None,
                   record.max_ntc_dc / 10 if has_ntc else None,
                   record.die_dc / 10 if measured or record.afe_dc is not None else None]
        values += [None] * 9 if single else [
                   f"0x{record.battery_status:04X}", f"0x{record.alarm_status:04X}",
                   f"0x{record.safety[0]:02X}", f"0x{record.safety[1]:02X}", f"0x{record.safety[2]:02X}",
                   p.AFE_STATES.get(record.afe_state, record.afe_state),
                   p.AFE_ERRORS.get(record.last_error, record.last_error),
                   p.describe_mask(record.peripheral, p.PERIPHERAL_BITS) if record.peripheral else "",
                   p.REG2_LIVE.get(record.reg2_live, record.reg2_live) if measured else ""]
        values += [record.uptime_s if not record.full else None,
                   "ok" if record.crc_ok else "DAMAGED"]
        sheet.append(values)
        row = sheet.max_row
        for column in (2, 9):
            sheet.cell(row=row, column=column).number_format = "yyyy-mm-dd hh:mm:ss"
        if not when:
            sheet.cell(row=row, column=3).fill = PatternFill("solid", fgColor=STALE_FILL)
        sheet.cell(row=row, column=5).fill = PatternFill("solid", fgColor=FAULT_FILL)
        for column in (11, 12, *range(13, 13 + max_cells + 4)):
            sheet.cell(row=row, column=column).number_format = "0.000"

    widths = {1: 7, 2: 20, 3: 15, 4: 24, 5: 40, 6: 40, 7: 14, 8: 8, 9: 20}
    for column in range(1, len(headers) + 1):
        sheet.column_dimensions[get_column_letter(column)].width = widths.get(column, 11)
    sheet.row_dimensions[1].height = 32
    sheet.freeze_panes = "C2"
    sheet.auto_filter.ref = f"A1:{get_column_letter(len(headers))}{max(sheet.max_row, 1)}"

    about = book.create_sheet("Board")
    lines = [("Exported", datetime.now().strftime("%Y-%m-%d %H:%M:%S")), ("Board", device or "—")]
    if info is not None:
        lines += [("Firmware", f"{info.firmware} · protocol {info.protocol}"), ("Cells", info.cells)]
    if summary is not None:
        lines += [("Records on the board", f"{summary.stored} of {summary.depth} slots"),
                  ("Records written ever", summary.newest_seq),
                  ("Write failures", summary.write_failures),
                  ("Storage", summary.status_text()),
                  ("Waiting to be written", p.describe_mask(summary.pending) if summary.pending else "nothing")]
    lines += [("Records in this file", len(rows)),
              ("Note", "Times are this PC's local time. A record is written only once the board clock is set; "
                       "it carries the time the fault rose. No cleared time: the fault was still active, or the "
                       "power was lost first.")]
    for key, value in lines:
        about.append([key, value])
        about.cell(row=about.max_row, column=1).font = Font(bold=True)
    about.column_dimensions["A"].width = 24
    about.column_dimensions["B"].width = 90

    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    book.save(path)
    return path


def open_file(path: Path) -> None:
    """Open with the default program (Excel on Windows)."""
    if sys.platform.startswith("win"):
        os.startfile(str(path))  # noqa: S606 - a file this program just wrote
    elif sys.platform == "darwin":
        subprocess.Popen(["open", str(path)])
    else:
        subprocess.Popen(["xdg-open", str(path)])
