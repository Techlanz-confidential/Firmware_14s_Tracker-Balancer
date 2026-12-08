"""Dashboard protocol and view tests, plus a C-to-Python layout cross-check.

The fault log record and advertising payload are produced by the firmware's own
C code (gcc, host stubs) and decoded with tools/bms_dashboard/protocol.py.
"""
import queue
import csv
import struct
import subprocess
import sys
import tempfile
import time
import tkinter as tk
from concurrent.futures import Future
from pathlib import Path
from unittest.mock import patch

here = Path(__file__).resolve().parent
project = here.parents[1]
sys.path.insert(0, str(project / "tools"))
from bms_dashboard import protocol as p  # noqa: E402
from bms_dashboard.app import Dashboard  # noqa: E402

DUMP_C = r"""
#include <stdio.h>
#include <string.h>
#include "5_Storage/bms_fault_log.h"
#include "3_BLE/bms_advertise.h"
#include "5_Storage/bms_config.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"
static unsigned char slot[48]; static int have;
int osal_snv_read(unsigned id, osalSnvLen_t n, void *o) { (void)id; if (!have) return 10; memcpy(o, slot, n); return 0; }
int osal_snv_write(unsigned id, osalSnvLen_t n, void *d) { (void)id; memcpy(slot, d, n); have = 1; return 0; }
#include <ti/common/nv/nvocmp.h>
static uint8_t appRead(NVINTF_itemID_t id, uint16_t off, uint16_t len, void *out)
{ return osal_snv_read(id.subID, len, out); }
static uint8_t appWrite(NVINTF_itemID_t id, uint16_t len, void *data)
{ return osal_snv_write(id.subID, len, data); }
void NVOCMP_loadApiPtrsMin(NVINTF_nvFuncts_t *f) { f->readItem = appRead; f->writeItem = appWrite; }
bStatus_t GapAdv_prepareLoadByHandle(uint8_t h, int f) { (void)h; (void)f; return 0; }
bStatus_t GapAdv_loadByHandle(uint8_t h, int t, uint16_t l, uint8_t *b) { (void)h; (void)t; (void)l; (void)b; return 0; }
bStatus_t GapAdv_abortLoad(void) { return 0; }
bStatus_t GapAdv_enable(uint8_t h, int o, uint16_t n) { (void)h; (void)o; (void)n; return 0; }
bStatus_t GapAdv_disable(uint8_t h) { (void)h; return 0; }
bStatus_t GapAdv_setParam(uint8_t h, int id, void *v) { (void)h; (void)id; (void)v; return 0; }
int main(void)
{
    BmsAfe_Reading r; uint8_t adv[17]; unsigned i;
    memset(&r, 0, sizeof(r));
    r.cellMap = 0x0003; r.channelMv[0] = 3321; r.channelMv[1] = 3456; r.stackMv = 6777;
    r.activeAfeFaults = 0x00000102u; r.batteryStatus = 0x0208; r.alarmStatus = 0xA55A;
    r.safety[1] = 0x04; r.safety[3] = 0x40; r.safety[5] = 0x02; r.dieTempDc = -15;
    r.ntcMeasured = 1; r.ntcDc[0] = -55; r.ntcDc[2] = 301; r.ntcDc[3] = 0; r.ntcDc[4] = 1; r.ntcDc[5] = 2;
    r.state = 4; r.lastError = 6; r.busRecoveries = 7; r.reg2Live = 2;
    r.model.ready = 1; r.model.socPercent = 42; r.model.batteryState = 2;
    BmsFaultLog_Init(0);
    BmsFaultLog_Note(0x80000001u, 60); BmsFaultLog_Note(0x2u, 60);
    if (!BmsFaultLog_Write(&r, 1700000123ull, 60, 0x21)) return 1;
    for (i = 0; i < 48; i++) printf("%02x", slot[i]);
    printf("\n");
    BmsAdv_Encode(adv, &r, 0x12);
    for (i = 0; i < 17; i++) printf("%02x", adv[i]);
    printf("\n");
    {
        BmsConfig c;
        BmsConfig_Defaults(&c);
        c.cellOffsetMv[13] = -9; c.ntcOffsetC[5] = -3; c.currentCalAfeMa = 2;
        for (i = 0; i < sizeof(c); i++) printf("%02x", ((const unsigned char *)&c)[i]);
        printf("\n");
    }
    return 0;
}
"""


def c_bytes():
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "dump.c"
        exe = Path(tmp) / "dump.exe"
        src.write_text(DUMP_C)
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Werror", "-Wno-unused-parameter", "-I", str(here),
                        "-I", str(project), str(src), str(project / "5_Storage/bms_fault_log.c"),
                        str(project / "3_BLE/bms_advertise.c"), str(project / "5_Storage/bms_config.c"),
                        str(project / "5_Storage/bms_thresholds.c"), "-o", str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.split()
    return bytes.fromhex(out[0]), bytes.fromhex(out[1]), bytes.fromhex(out[2])


def test_layouts_match_firmware():
    record_bytes, adv_bytes, cfg_bytes = c_bytes()
    cfg = p.config_record(cfg_bytes)
    assert cfg["deviceName"] == "VouwlBatt" and cfg["batteryId"] == "VOUWL_Batt_01" and cfg["chemistry"] == "LiPo"
    assert cfg["cellCount"] == 14 and cfg["capacityMah"] == 30000 and cfg["maxDischargeCurrentMa"] == 110000
    assert cfg["cellOffsetMv"][13] == -9 and cfg["ntcOffsetC"][5] == -3 and cfg["currentCalAfeMa"] == 2
    assert cfg["ntcNominalR"] == [10000] * 6 and cfg["ntcEnabledMask"] == 0x3D and cfg["shuntUohmX10"] == 1100
    assert cfg["lvl1LandingDv"] == 609 and cfg["lvl2LandingDv"] == 469 and cfg["password"] == ""
    assert cfg["protRecoveryMs"] == 10000 and cfg["otDelayMs"] == 10000
    assert p.config_record(cfg_bytes[:152])["passiveStopMv"] == cfg["passiveStopMv"]
    record = p.log_record(record_bytes)
    assert record.crc_ok and record.seq == 1 and record.epoch == 1700000123 and record.uptime_s == 60
    assert record.new_faults == 0x80000003 and record.merged == 1 and record.active_faults == 0x102
    assert record.battery_status == 0x0208 and record.alarm_status == 0xA55A
    assert (record.min_cell_mv, record.max_cell_mv, record.stack_10mv) == (3321, 3456, 677)
    assert (record.die_dc, record.min_ntc_dc, record.max_ntc_dc) == (-15, -55, 301)
    assert record.safety == bytes((4, 0x40, 2)) and record.afe_state == 4 and record.last_error == 6
    assert record.peripheral == 0x21 and record.bus_recoveries == 7 and record.measured and record.reg2_live == 2
    assert p.describe_mask(record.new_faults) == "Cell overvoltage, Cell undervoltage, I2C driver reopened"
    damaged = bytearray(record_bytes)
    damaged[20] ^= 1
    assert not p.log_record(bytes(damaged)).crc_ok

    summary = p.advert({p.COMPANY_ID: adv_bytes})
    assert summary is not None and summary.soc == 42 and summary.state == 2 and summary.measured
    assert summary.fault and not summary.reg2_on and not summary.afe_down
    assert abs(summary.stack_v - 6.77) < 1e-9 and (summary.min_cell_mv, summary.max_cell_mv) == (3321, 3456)
    assert summary.faults == 0x102 and summary.peripheral == 0x12 and summary.build == 2
    assert p.advert({0x1234: adv_bytes}) is None and p.advert({p.COMPANY_ID: adv_bytes[:16]}) is None
    old = p.advert({p.COMPANY_ID: bytes((2,)) + adv_bytes[1:16]})  # format 2 boards still decode
    assert old is not None and old.build is None and old.soc == 42


def test_commands_and_frames():
    assert p.reg2_command(True) == bytes((0x15, 1, 0, 0)) and p.reg2_command(False) == bytes((0x15, 0, 0, 0))
    assert p.find_command() == bytes((0x1D, 1, 0, 0)) and p.find_command(False) == bytes((0x1D, 0, 0, 0))
    assert p.clock_read_command() == bytes((0x14, 0, 0, 0))
    assert p.clock_set_command(0x100000001) == struct.pack("<BQ", 0x13, 0x100000001)
    assert p.clock_epoch(p.Ack(0x14, 0, struct.pack("<Q", 0))) == 0
    for bad in (0, -1, p.CLOCK_MAX + 1, True):
        try:
            p.clock_set_command(bad)
        except ValueError:
            pass
        else:
            raise AssertionError("clock range")
    assert p.log_command(43) == bytes((0x16, 43, 0, 0)) and p.log_command(0xFF) == bytes((0x16, 0xFF, 0, 0))
    for bad in (100, -1, 0x100):
        try:
            p.log_command(bad)
        except ValueError:
            pass
        else:
            raise AssertionError("log age range")
    assert p.decode(b"\xAB" * 19) is None
    assert p.config_write(13, "VouwlPack-0042-ABCDE") == [bytes((0x19, 13, 0, 16)) + b"VouwlPack-0042-A",
                                                          bytes((0x19, 13, 16, 4)) + b"BCDE"]
    assert p.config_write(16, -7, index=3) == [bytes((0x19, 16, 3, 2, 0xF9, 0xFF))]
    assert p.config_submit() == bytes((0x1A, 1, 0, 0)) and p.config_discard() == bytes((0x1A, 0, 0, 0))
    for bad in (lambda: p.config_write(13, "x" * 21), lambda: p.config_write(16, 1, index=14),
                lambda: p.config_write(99, 1)):
        try:
            bad()
        except ValueError:
            pass
        else:
            raise AssertionError("config write checks")
    fault_map = struct.pack("<BBIIIBBBBH", 0xAB, 1, 0x8002, 0x8003, 55, 2, 1, 0x0D, 0xDD, 0x1234)
    body = p.decode(fault_map).body
    assert (body.active, body.latched, body.cycle, body.reg2_outcome, body.reg2_live) == (0x8002, 0x8003, 55, 2, 1)
    assert (body.reg12_config, body.reg12_sent, body.log_seq16) == (0x0D, 0xDD, 0x1234)
    assert p.FAULT_BITS[2] == "Charge overcurrent" and p.FAULT_BITS[3] == "Discharge overcurrent"
    thr_voltage = p.decode_thresholds(struct.pack("<7H4hH12x", 4250, 4210, 2800, 3000, 250, 250, 4200, 600, 550, 0, 50, 0xCFFF))
    assert len(thr_voltage) == 12 and "occTrip10mA" not in thr_voltage
    thr_current = p.decode_thresholds(struct.pack("<7H4h7H", 4250, 4210, 2800, 3000, 250, 250, 4200, 600, 550, 0, 50, 0xCFFF,
                                                  3500, 33, 11000, 50, 16500, 7))
    assert len(thr_current) == 18 and thr_current["occTrip10mA"] == 3500 and thr_current["ocd2DelayMs"] == 7
    summary_ack = struct.pack("<BBBBIBBHHBBI", 0xA6, 1, 0x16, 0, 77, 32, 32, 3, 9, 2, 2, 1 << 15)
    summary = p.log_summary(p.decode(summary_ack).body)
    assert (summary.newest_seq, summary.stored, summary.write_failures, summary.merged, summary.pending) == (77, 32, 3, 9, 1 << 15)
    assert summary.status_text() == "last write failed"
    info_ack = struct.pack("<BBBB4BHHBBHHBB", 0xA6, 1, 0x17, 0, 0, 4, 0, 2, 0x7695, 0xCFFF, 3, 0x0D, 0xAAAA, 0xAAAA, 1, 4)
    info = p.device_info(p.decode(info_ack).body)
    assert info.firmware == "0.4.0" and info.device_number == 0x7695 and info.cells == 14 and info.config_flags == 3
    # 0xAD: advertising counters, then the stalled-link drops (bms_link_guard.h) in [12..14].
    adv_info = struct.pack("<BBHHHBBBBHB5x", 0xAD, 3, 120, 2, 1, 0x16, 1, 2, 32, 4, 0x3A)
    stats = p.decode(adv_info).body
    assert (stats.published, stats.refused, stats.reenabled, stats.last_status, stats.attached) == (120, 2, 1, 0x16, True)
    assert (stats.link_drops, stats.last_drop_status) == (4, 0x3A)
    older = p.decode(struct.pack("<BBHHHBBBB8x", 0xAD, 3, 5, 0, 0, 0, 1, 2, 32)).body
    assert (older.link_drops, older.last_drop_status) == (0, 0)  # firmware before the guard sends zeros
    assert older.self_reset is None and older.watchdog is None    # [19] bit 7 clear: fields absent
    # [15..18] why the previous run reset itself (bms_recovery.h), [19] 0x80 present + bit 0 watchdog.
    reset_info = struct.pack("<BBHHHBBBBHB4BB", 0xAD, 3, 1, 0, 0, 0, 1, 2, 32, 0, 0xFF, 1, 0x06, 0, 12, 0x81)
    stats = p.decode(reset_info).body
    assert stats.self_reset == (1, 0x06, 0, 12) and stats.watchdog is True
    assert p.self_reset_text(*stats.self_reset) == "BLE stack assert: ICall timeout (stack hung), after 12 min"
    assert p.self_reset_text(0, 0, 0, 0) == "none recorded"
    assert p.self_reset_text(1, 0x0B, ord("B"), 255) == "BLE stack assert: task stack overflow (task B..), after 254+ min"
    assert p.self_reset_text(2, 4, 0x3A, 1).startswith("link the stack would not end (4 disconnect requests")
    assert p.self_reset_text(3, 2, 0x13, 0) == "BLE start-up failed: advertising (status 0x13), after 0 min"
    # PMCTL RSTSTA words (driverlib pmctl.h PMCTL_RESET_*).
    assert p.reset_register_text(0x00) == "power-on"
    assert p.reset_register_text(0x01) == "reset pin"
    assert p.reset_register_text(0x36) == "watchdog"
    assert p.reset_register_text(0x46) == "firmware (Power_reset)"
    assert p.reset_register_text(0x56) == "debugger (SWD)"
    assert p.reset_register_text(0x26) == "CPU lockup"
    assert p.reset_register_text(0x0E) == "LF clock loss, thermal shutdown"
    assert p.reset_register_text(0x30000) == "wake from shutdown (IO)"


class FakeLink:
    def __init__(self):
        self.events = queue.Queue()
        self.sent = []
        self.records = {}

    @staticmethod
    def done(value):
        future = Future()
        future.set_result(value)
        return future

    def start_scan(self):
        return self.done(None)

    def connect(self, address):
        self.events.put(("link", f"Connected to {address}", True))
        return self.done(None)

    def disconnect(self):
        return self.done(None)

    def summary_ack(self):
        stored = len(self.records)
        extra = struct.pack("<IBBHHBBI", max(self.records, default=0), stored, 32, 0, 0, 2, 0, 0)
        return p.Ack(0x16, 0, extra)

    def send(self, payload):
        self.sent.append(bytes(payload))
        if payload[0] == 0x17:
            extra = bytes((0, 4, 0, 2)) + struct.pack("<HHBBHHBB", 0x7695, 0xCFFF, 3, 0x0D, 0x1111, 0x1111, 1, 4)
            return self.done(p.Ack(0x17, 0, extra))
        if payload[0] == 0x16:
            return self.done(self.summary_ack())
        return self.done(p.Ack(payload[0], 0, bytes(16)))

    def read_log(self, age):
        newest = max(self.records)
        return self.done((self.summary_ack(), self.records.get(newest - age)))


def record(seq, faults):
    raw = struct.pack("<IIIII5H3h3sBBBBBBB", seq, 0, 60 * seq, faults, faults, 0, 0, 3300, 3310, 990,
                      250, 200, 270, bytes(3), 4, 0, 0, 0, 0, 1, 1)
    raw += struct.pack("<H", p.crc16_ccitt(raw))
    return p.log_record(raw)


def test_dashboard_view():
    root = tk.Tk()
    root.withdraw()
    try:
        link = FakeLink()
        link.records = {1: record(1, 1 << 15), 2: record(2, 1 << 1)}
        confirmations = []
        view = Dashboard(root, link, confirm=lambda title, text: confirmations.append(text) or True)
        link.events.put(("scan", "AA:BB", "VouwlBatt", -60, None))
        view.pump()
        link.events.put(("scan", "AA:BB", "VouwlBatt", -61, None))
        view.pump()
        assert view.scan_rows.get(view.device.get()) == "AA:BB"
        view.toggle_connection()
        view.pump()
        view.pump()
        assert view.connected and link.sent[0] == bytes((0x17, 0, 0, 0))
        assert bytes((0x14, 0, 0, 0)) in link.sent
        assert view.live.board.get("Firmware") == "0.4.0 · protocol 2"
        assert view.live.board.get("Board clock") == "not synchronized"
        assert str(view.live.read_clock_button.cget("state")) == "normal"
        assert view.board.get("Settings on the AFE") == "applied, verified"
        assert not any(cmd[0] == p.CMD_FAULT_LOG for cmd in link.sent)
        view.tabs.select(1)  # the cells page does not ask for the fault log
        view._tab_changed()
        view.pump()
        assert not any(cmd[0] == p.CMD_FAULT_LOG for cmd in link.sent)
        assert view.tabs.tab(1, "text") == "Cells and temperatures"
        view.tabs.select(view.faults_page)
        view._tab_changed()
        view.pump()
        rows = [view.log_table.item(item, "values") for item in view.log_table.get_children()]
        assert [int(row[0]) for row in rows] == [2, 1] and rows[0][2] == "Cell undervoltage"

        # Faults: chips and events.
        link.events.put(("frame", p.decode(struct.pack("<BBIIIBBBBH", 0xAB, 1, 0, 0, 5, 0, 0, 0x0D, 0, 2))))
        link.events.put(("frame", p.decode(struct.pack("<BBIIIBBBBH", 0xAB, 1, 0x2, 0x8002, 6, 2, 1, 0x0D, 0xDD, 2))))
        view.pump()
        assert view.afe_chips.state(1) == "active" and view.afe_chips.state(15) == "latched"
        assert view.afe_chips.state(0) == "clear" and view.reg2.get("Last byte sent") == "0xDD"
        assert view.reg2.get("Commanded") == "On (commanded)" and "REG1 on 3.3 V" in view.reg2.get("REG12 Config")
        log_text = view.events.get("1.0", "end")
        assert "Fault active: Cell undervoltage" in log_text and "REG2: Switched on" in log_text

        # A new log record on the board is fetched by itself.
        link.records[3] = record(3, 1 << 8)
        link.events.put(("frame", p.decode(struct.pack("<BBIIIBBBBH", 0xAB, 1, 0x2, 0x8002, 7, 2, 1, 0x0D, 0xDD, 3))))
        view.pump()
        view.pump()
        assert int(view.log_table.item(view.log_table.get_children()[0], "values")[0]) == 3

        # Recovery view: AFE engine, stalled cycles, stale telemetry.
        status = struct.pack("<BB3BBBBHHBBHHH", 0xA3, 1, 0, 0, 0, 5, 2, 3, 0, 0, 1, 4, 17, 100, 0)
        link.events.put(("frame", p.decode(status)))
        link.events.put(("frame", p.decode(struct.pack("<BBII4xhI", 0xA7, 1, 5000, 99, 0, 3))))
        view.pump()
        assert view.recovery.get("AFE engine").startswith("Waiting for I2C recovery")
        assert view.recovery.get("I2C driver reopened") == "4" and view.recovery.get("Failed AFE transactions") == "17"
        view.cycles_changed -= 10
        view.refresh()
        assert view.recovery.get("AFE measuring") == "stalled at cycle 99"
        view.last_frame = time.monotonic() - 9
        view.refresh()
        assert view.recovery.get("Telemetry").startswith("no frame for")

        # The live tab's recording control captures BLE frames even on another tab.
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "charge.csv"
            with patch("tkinter.filedialog.asksaveasfilename", return_value=str(path)):
                view.csv_button.invoke()
            assert view.csv_button.cget("text") == "Stop CSV"
            wire = struct.pack("<BBff4xIBB", 0xB1, 4, 3.0, 12.5, 99, 1, 1)
            link.events.put(("frame", p.decode(wire)))
            view.pump()
            view.csv_button.invoke()
            with path.open(encoding="utf-8-sig", newline="") as file:
                rows = list(csv.DictReader(file))
            assert rows[0]["event"] == "recording_started" and rows[0]["device"] == "AA:BB"
            assert any(r["event"] == "device_info" for r in rows)
            assert rows[-1]["raw_hex"] == wire.hex() and rows[-1]["matlab_cycle_count"] == "3.0"
            assert rows[-1]["FaultMap_reg12_config"] == "13" and rows[-1]["cc3_ma"] == "0"  # 0xA7 [14..15] = 0 mA
            assert abs(float(rows[-1]["matlab_capacity_sum"]) - 12.5) < 1e-6

        # Regulator OTP provisioning image: frame 0xB2 in Board configuration.
        otp = bytes([0xB2, 9, 1, 8, 0x08, 0x81, 0x00, 0x00, 0x01, 0xCD, 0x80, 0, 0, 0, 0, 0, 0x03, 0xCD, 0x01, 4])
        link.events.put(("frame", p.decode(otp)))
        view.pump()
        row = view.board.get("Regulator OTP")
        assert row.startswith("TRIAL image: TRIAL OK") and "REG12 0x00→0xCD" in row and "REG1 on now" in row
        burned = bytes([0xB2, 10, 2, 9]) + otp[4:13] + bytes([0x80, 0, 0, 0x07]) + otp[17:]
        assert p.otp_text(burned).startswith("BURN image: BURNED") and "write 0x80" in p.otp_text(burned)
        lost = bytes([0xB2, 10, 2, 11]) + otp[4:16] + bytes([0x05]) + otp[17:]
        assert "OTP_WRITE was sent" in p.otp_text(lost)  # I2C error after the write: unknown result

        # REG2 asks first, then sends exactly 0x15 1 0 0.
        view.request_reg2(True)
        view.pump()
        assert confirmations and link.sent[-1] == bytes((0x15, 1, 0, 0))
        view.confirm = lambda title, text: False
        sent = len(link.sent)
        view.request_reg2(False)
        assert len(link.sent) == sent
    finally:
        root.destroy()


def test_current_calibration_pair():
    from bms_dashboard.config_panel import calibration_pair
    assert calibration_pair(40.6, [-22740] * 16) == (40600, 22740)   # discharge: magnitudes
    assert calibration_pair(-20.0, [19900, 20100] * 8) == (20000, 20000)
    for meter, samples in ((40.6, [None] * 16), (40.6, [22740, -22740] * 8), (40.6, [20000, 23000] * 8),
                           (1.0, [1000] * 16), (40.6, [200000] * 16)):
        try:
            calibration_pair(meter, samples)
        except ValueError:
            continue
        raise AssertionError((meter, samples))


if __name__ == "__main__":
    test_layouts_match_firmware()
    test_commands_and_frames()
    test_dashboard_view()
    test_current_calibration_pair()
    print("Dashboard protocol, layout cross-check and view tests passed")
