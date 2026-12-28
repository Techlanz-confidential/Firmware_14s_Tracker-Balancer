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
from datetime import datetime
import tkinter as tk
from concurrent.futures import Future
from pathlib import Path
from unittest.mock import patch

here = Path(__file__).resolve().parent
project = here.parents[1]
sys.path.insert(0, str(project / "tools"))
from bms_dashboard import protocol as p  # noqa: E402

from bms_dashboard.app import Dashboard, cleared_text, detail_text  # noqa: E402

DUMP_C = r"""
#include <stdio.h>
#include <string.h>
#include "5_Storage/bms_fault_log.h"
#include "5_Storage/bms_flash.h"
#include "5_Storage/bms_crc.h"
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
uint8_t BmsAfe_EngineState(void) { return 4; }
uint8_t BmsAfe_LastError(void) { return 0; }
static uint8_t flash[BMS_FLASH_LOG_SIZE];
const uint8_t *BmsFlash_LogPtr(uint32_t o) { return &flash[o]; }
bool BmsFlash_LogErase(uint32_t o) { memset(&flash[o], 0xFF, BMS_FLASH_PAGE); return true; }
bool BmsFlash_LogProgram(uint32_t o, const void *s, uint32_t n) { memcpy(&flash[o], s, n); return true; }
bStatus_t GapAdv_prepareLoadByHandle(uint8_t h, int f) { (void)h; (void)f; return 0; }
bStatus_t GapAdv_loadByHandle(uint8_t h, int t, uint16_t l, uint8_t *b) { (void)h; (void)t; (void)l; (void)b; return 0; }
bStatus_t GapAdv_abortLoad(void) { return 0; }
bStatus_t GapAdv_enable(uint8_t h, int o, uint16_t n) { (void)h; (void)o; (void)n; return 0; }
bStatus_t GapAdv_disable(uint8_t h) { (void)h; return 0; }
bStatus_t GapAdv_setParam(uint8_t h, int id, void *v) { (void)h; (void)id; (void)v; return 0; }
bool BmsCore_ButtonFlag(void) { return true; }
int main(void)
{
    BmsAfe_Reading r; uint8_t adv[20]; unsigned i;
    memset(&r, 0, sizeof(r));
    r.cellMap = 0x0003; r.channelMv[0] = 3321; r.channelMv[1] = 3456; r.packMv = 6777; r.stackMv = 6800;
    r.activeAfeFaults = 0x00000102u; r.batteryStatus = 0x0208; r.alarmStatus = 0xA55A;
    r.safety[1] = 0x04; r.safety[3] = 0x40; r.safety[5] = 0x02; r.dieTempDc = -15;
    r.ntcMeasured = 1; r.ntcDc[0] = -55; r.ntcDc[2] = 301; r.ntcDc[3] = 0; r.ntcDc[4] = 1; r.ntcDc[5] = 2;
    r.state = 4; r.lastError = 6; r.busRecoveries = 7; r.reg2Live = 2;
    r.model.ready = 1; r.model.socPercent = 42; r.model.batteryState = 2;
    r.cc3Current = 2500; r.currentUnit = 3; r.currentsCycle = 9; /* 25.00 A in 10 mA */
    memset(flash, 0xFF, sizeof(flash));
    r.cc3Current = -2500;
    BmsFaultLog_Init(0);
    FaultSample frozen;
    FaultSample_Copy(&frozen, &r);
    BmsFaultLog_Step(0x80001341u, 0u, &frozen, 0, 60, 1, 312u);   /* captured, clock not set; bits 9 and 31 never */
    for (i = 0; i < 4; i++) BmsFaultLog_Step(0u, 0u, &frozen, 1700000123ull + i, 70 + i, 1, 313u); /* written, one a second */
    BmsFaultLog_Step(0u, 0x80001341u, &frozen, 1700000200ull, 147, 1, 313u); /* all gone */
    for (i = 0; i < 4; i++) BmsFaultLog_Step(0u, 0u, &frozen, 1700000201ull + i, 148 + i, 1, 313u);
    for (unsigned age = 4; age-- > 0;) for (i = 0; i < 48; i++) printf("%02x", ((const unsigned char *)BmsFaultLog_Read((uint16_t)age))[i]);
    printf("\n");
    r.cc3Current = 2500;
    BmsAdv_Encode(adv, &r, 0x12, 22000u);
    for (i = 0; i < 20; i++) printf("%02x", adv[i]);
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


def c_bytes(build):
    """What the firmware sends and stores; build: 1 voltage, 2 current (1_Init/bms_build_config.h)."""
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "dump.c"
        exe = Path(tmp) / "dump.exe"
        src.write_text(DUMP_C)
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Werror", "-Wno-unused-parameter", f"-DBMS_BUILD_MODE={build}u", "-I", str(here),
                        "-I", str(project), str(src), str(project / "5_Storage/bms_fault_log.c"),
                        str(project / "3_BLE/bms_advertise.c"), str(project / "5_Storage/bms_config.c"),
                        str(project / "5_Storage/bms_thresholds.c"), str(project / "5_Storage/bms_current_cal.c"),
                        "-o", str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.split()
    return tuple(bytes.fromhex(part) for part in out)


def test_layouts_match_firmware(build):
    fault_bytes, adv_bytes, cfg_bytes = c_bytes(build)
    cfg = p.config_record(cfg_bytes)
    assert cfg["deviceName"] == "VouwlBatt" and cfg["batteryId"] == "VOUWL_Batt_01" and cfg["chemistry"] == {12: "LiHV", 14: "LiPo"}[p.CELLS]
    assert cfg["cellCount"] == p.CELLS and cfg["capacityMah"] == {12: 22000, 14: 30000}[p.CELLS] and cfg["maxDischargeCurrentMa"] == 110000
    assert cfg["cellOffsetMv"][13] == -9 and cfg["ntcOffsetC"][5] == -3 and cfg["currentCalAfeMa"] == 2
    assert cfg["ntcNominalR"] == [10000] * 6 and cfg["ntcEnabledMask"] == 6 and cfg["shuntUohmX10"] == 1100
    assert cfg["lvl1LandingDv"] == round(43.5 * p.CELLS) and cfg["lvl2LandingDv"] == round(33.5 * p.CELLS) and cfg["password"] == ""
    assert cfg["protRecoveryMs"] == 10000 and cfg["otDelayMs"] == 10000
    assert cfg["covWarnMv"] == 4360 and cfg["cuvWarnMv"] == 3000
    assert cfg["otWarnDc"] == 550 and cfg["utWarnDc"] == 50
    assert cfg["povWarn10mV"] == 436 * p.CELLS and cfg["puvWarn10mV"] == 300 * p.CELLS
    assert cfg["warnDetectMs"] == 2000 and cfg["warnRecoveryMs"] == 2000
    assert cfg["flightLogEnabled"] == 0 and cfg["buildMode"] == build
    assert p.config_record(cfg_bytes[:152])["passiveStopMv"] == cfg["passiveStopMv"]
    assert p.config_record(cfg_bytes[:156])["otDelayMs"] == 10000
    # One 48-byte record for each fault (firmware 0.6.56+), with only the readings that belong to it.
    assert len(fault_bytes) == 4 * 48
    ov, sensor, hot_afe, hot = [p.log_record(fault_bytes[i:i + 48]) for i in range(0, 192, 48)]
    for number, (one, bit, name) in enumerate(((ov, 0, "Cell overvoltage"), (sensor, 6, "Current sensor fault"),
                                               (hot_afe, 8, "AFE chip overtemperature"), (hot, 12, "Overtemperature")), 1):
        assert one.crc_ok and one.full and one.fault == bit and one.seq == number and one.cycle_count == 312
        assert one.epoch == 1700000123 - 10 and one.clear_epoch == 1700000200 and one.lasted_s == 87 and not one.clear_only
        assert one.pack_state == 2 and p.describe_mask(one.new_faults) == name
        assert cleared_text(one).endswith(" · 1m 27s")
        assert detail_text(one).startswith(f"{name}, when it started\nPack state Discharge  ·  cycle 312")
    assert ov.cells == [3321, 3456] and (ov.min_cell_mv, ov.max_cell_mv) == (3321, 3456) and not ov.ntc_dc
    assert "1: 3.321 V   2: 3.456 V" in detail_text(ov) and "°C" not in detail_text(ov)
    if build == 2:
        assert sensor.current_ca == -2500 and "Current -25.00 A" in detail_text(sensor)
    else:
        assert sensor.current_ca is None
    assert not sensor.cells
    assert hot_afe.afe_dc == -15 and "AFE chip -1.5 °C" in detail_text(hot_afe)
    assert hot.ntc_dc == (-55, 0, 301, 0, 1, 2) and "NTC3 30.1" in detail_text(hot) and not hot.cells
    damaged = bytearray(fault_bytes[:48])
    damaged[20] ^= 1
    assert not p.log_record(bytes(damaged)).crc_ok
    # The 96-byte snapshot of firmware 0.6.32 .. 0.6.55 still decodes, from boards that have it.
    raw = struct.pack(p.FULL_FMT[:-1], 6, 1700000113, 3, 0x102, 3321, 3456, *[0xFFFF] * 14, -55, 0, 301, 0, 1, 2, 2500, 677,
                      0x0208, 0xA55A, -15, bytes((4, 0x40, 2)), 4, 6, 0x21, 0, 0x2D, 312, 1700000200, 3456, 3321)
    record_bytes = raw + struct.pack("<H", p.crc16_ccitt(raw))
    record = p.log_record(record_bytes)
    assert len(record_bytes) == 96 and record.full and record.crc_ok and record.cycle_count == 312 and record.fault is None
    assert record.lasted_s == 87 and (record.clear_max_mv, record.clear_min_mv) == (3456, 3321)
    detail = detail_text(record)
    assert "1: 3.321 V   2: 3.456 V" in detail and "Pack 6.77 V" in detail and "When it cleared: cells 3.321 to 3.456 V" in detail
    assert record.cells == [3321, 3456] and record.ntc_dc == (-55, 0, 301, 0, 1, 2) and record.measured and record.reg2_live == 2
    # So does the 48-byte record of firmware up to 0.6.31, alone and inside a 96-byte one.
    raw = struct.pack(p.LOG_FMT[:-1], 5, 1600000000, 300, 1, 0, 0, 0, 3301, 3302, 660, 0, 201, 222, bytes(3), 0, 0, 0, 0, 0, 1, 1)
    v1 = raw + struct.pack("<H", p.crc16_ccitt(raw))
    raw = v1 + b"\xFF" * 29 + b"\x10" + b"\xFF" * 16
    old_bytes = raw + struct.pack("<H", p.crc16_ccitt(raw))
    for data in (v1, old_bytes):
        old = p.log_record(data)
        assert not old.full and old.crc_ok and old.seq == 5 and old.uptime_s == 300 and old.fault is None
        assert (old.min_cell_mv, old.max_cell_mv, old.min_ntc_dc, old.max_ntc_dc) == (3301, 3302, 201, 222)
    # Three 0xAC parts (48 B, both kinds) and six (96 B) assemble; mixed sizes do not. The age is its low byte.
    for data, tag, count, age in ((fault_bytes[:48], 0x30, 3, 7), (fault_bytes[:48], 0x30, 3, 263), (record_bytes, 0x60, 6, 7),
                                  (v1, 0x00, 3, 7)):
        assembler = p.LogAssembler(age)
        done = [assembler.add(p.decode(bytes((0xAC, 1, 7, tag | i)) + data[16 * i:16 * i + 16]).body)
                for i in range(count)]
        assert done == [False] * (count - 1) + [True] and assembler.record().crc_ok
    assembler = p.LogAssembler(7)
    assembler.add(p.decode(bytes((0xAC, 1, 7, 0x60)) + record_bytes[:16]).body)
    assert not assembler.add(p.decode(bytes((0xAC, 1, 7, 0x31)) + record_bytes[16:32]).body)
    assert p.decode(bytes((0xAC, 1, 7, 0x80)) + bytes(16)).body.part is None

    summary = p.advert({p.COMPANY_ID: adv_bytes})
    assert summary is not None and summary.soc == 42 and summary.state == 2 and summary.measured
    assert summary.fault and not summary.reg2_on and not summary.afe_down
    assert abs(summary.stack_v - 6.77) < 1e-9 and (summary.min_cell_mv, summary.max_cell_mv) == (3321, 3456)
    assert summary.faults == 0x102 and summary.peripheral == 0x12 and summary.build == build and summary.product_id == 1
    assert summary.button  # wkButtonFlag beside the algorithm
    quiet = adv_bytes[:16] + bytes((adv_bytes[16] & 0x7F,)) + adv_bytes[17:]
    assert not p.advert({p.COMPANY_ID: quiet}).button and p.advert({p.COMPANY_ID: quiet}).build == summary.build
    assert summary.capacity_mah == 22000
    assert p.advert({0x1234: adv_bytes}) is None and p.advert({p.COMPANY_ID: adv_bytes[:16]}) is None
    for pid, name in ((1, "IBIS"), (2, "Falcon"), (3, "Merlin")):
        f5 = bytes((5,)) + adv_bytes[1:17] + bytes((pid, 0xB8, 0x0B))
        s5 = p.advert({p.COMPANY_ID: f5})
        assert s5 is not None and s5.product_id == pid and p.PRODUCT_IDS[s5.product_id] == name and s5.capacity_mah == 30000
        f4 = bytes((4,)) + adv_bytes[1:17] + bytes((pid,))
        s4 = p.advert({p.COMPANY_ID: f4})
        assert s4 is not None and s4.product_id == pid and p.PRODUCT_IDS[s4.product_id] == name and s4.build == build and s4.capacity_mah is None
    f3 = p.advert({p.COMPANY_ID: bytes((3,)) + adv_bytes[1:17]})  # format 3 boards still decode
    assert f3 is not None and f3.build == build and f3.product_id is None
    old = p.advert({p.COMPANY_ID: bytes((2,)) + adv_bytes[1:16]})  # format 2 boards still decode
    assert old is not None and old.build is None and old.product_id is None and old.soc == 42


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
    assert p.log_command(124) == bytes((0x16, 124, 0, 0)) and p.log_command(0xFE)[1] == 0xFE
    assert p.log_record_command(43) == bytes((0x16, 43, 0, 0)) and p.log_record_command(254) == bytes((0x16, 254, 0, 0))
    assert p.log_record_command(255) == bytes((0x16, 0xFF, 0, 1)) and p.log_record_command(419) == bytes((0x16, 163, 1, 1))
    assert p.buzzer_command(True) == bytes((0x24, 1, 0, 0)) and p.buzzer_command(False) == bytes((0x24, 0, 0, 0))
    for bad in (-1, 0x100, True):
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
    from bms_dashboard.config_panel import LABELS
    assert "count" in LABELS[23] and p.CFG_FIELDS[23][1] == "ntcEnabledMask"
    for n in range(1, 7):
        assert p.config_write(23, n) == [bytes((0x19, 0x17, 0, 1, n))]
    for bad in (lambda: p.config_write(23, 0), lambda: p.config_write(23, 7),
                lambda: p.config_write(23, 0x3f), lambda: p.config_write(13, "x" * 21), lambda: p.config_write(16, 1, index=14),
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
    assert p.FAULT_BITS[4] == "Pack overvoltage" and p.FAULT_BITS[5] == "Pack undervoltage"
    thr_voltage = p.decode_thresholds(struct.pack("<7H4hH12x", 4250, 4210, 2800, 3000, 250, 250, 4200, 600, 550, 0, 50, 0xCFFF))
    assert len(thr_voltage) == 12 and "occTrip10mA" not in thr_voltage
    thr_vtg_pack = p.decode_thresholds(struct.pack("<7H4hH12x6H12x", 4250, 4210, 2800, 3000, 6700, 6700, 4200,
                                                   600, 550, 0, 50, 0xCFFF, 5950, 5894, 3920, 4200, 6700, 6700))
    assert len(thr_vtg_pack) == 19 and thr_vtg_pack["shutdownMv"] == 0  # older firmware sends 0 there
    assert thr_vtg_pack["packOvTrip10mV"] == 5950 and thr_vtg_pack["packUvDelayMs"] == 6700
    thr_shutdown = p.decode_thresholds(struct.pack("<7H4hH12x7H4B", 4250, 4210, 2800, 3000, 6700, 6700, 4200,
                                                   600, 550, 0, 50, 0xCFFF, 5950, 5894, 3920, 4200, 6700, 6700, 2500, 3, 40, 25, 7))
    assert len(thr_shutdown) == 23 and thr_shutdown["shutdownMv"] == 2500
    assert [thr_shutdown[name] for name in p.TEMP_TIME_FIELDS] == [3, 40, 25, 7]
    assert p.ALL_THRESHOLD_FIELDS[24:] == ("shutdownMv",) + p.TEMP_TIME_FIELDS  # the ids of 0x11
    thr_current = p.decode_thresholds(struct.pack("<7H4h7H", 4250, 4210, 2800, 3000, 250, 250, 4200, 600, 550, 0, 50, 0xCFFF,
                                                  3500, 33, 11000, 50, 16500, 7))
    assert len(thr_current) == 18 and thr_current["occTrip10mA"] == 3500 and thr_current["ocd2DelayMs"] == 7
    summary_ack = struct.pack("<BBBBIBBHHBBI", 0xA6, 1, 0x16, 0, 77, 32, 32, 3, 9, 2, 2, 1 << 15)
    summary = p.log_summary(p.decode(summary_ack).body)
    assert (summary.newest_seq, summary.stored, summary.write_failures, summary.merged, summary.pending) == (77, 32, 3, 9, 1 << 15)
    assert summary.status_text() == "last write failed"
    many = p.log_summary(p.decode(struct.pack("<BBBBIBBHHBBI", 0xA6, 1, 0x16, 0, 900, 255, 255, 0, 412, 2, 0, 0)).body)
    assert (many.newest_seq, many.stored, many.depth, many.merged) == (900, 412, 420, 0)  # firmware 0.6.56+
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
        assert any(cmd[0] == 0x13 for cmd in link.sent)  # the clock read 0: set from this PC
        assert view.live.board.get("Firmware") == "0.4.0 · protocol 2"
        assert view.live.board.get("Board clock") == "not synchronized"
        assert str(view.live.read_clock_button.cget("state")) == "normal"
        assert view.board.get("Settings on the AFE") == "applied, verified"
        assert not any(cmd[0] == p.CMD_FAULT_LOG for cmd in link.sent)
        view.tabs.select(1)  # the details page does not ask for the fault log
        view._tab_changed()
        view.pump()
        assert not any(cmd[0] == p.CMD_FAULT_LOG for cmd in link.sent)
        assert view.tabs.tab(1, "text") == "Details"
        view.tabs.select(view.faults_page)
        view._tab_changed()
        view.pump()
        rows = [view.log_table.item(item, "values") for item in view.log_table.get_children()]
        assert [int(row[0]) for row in rows] == [2, 1] and rows[0][3] == "Cell undervoltage" and rows[0][2] == "not recorded"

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

            def cell_set(seq, mvs, at, skip=(), again=False):
                """The three frames of one set, 40 ms apart, as the board sends them."""
                mvs = (list(mvs) + [0, 0])[:14]
                frames = [struct.pack("<BB8HH", 0xA1, seq, *mvs[:8], 4958), struct.pack("<BB6HhHH", 0xA2, seq, *mvs[8:], 251, 0x0100, 0),
                          struct.pack("<BB3BBBBHHBBHHH", 0xA3, seq, 0, 0, 0, 4, 0, 3, 0, 0, 1, 4, 17, 100, 0)]
                for i, raw in enumerate(frames + ([frames[2]] if again else [])):
                    if i not in skip:
                        body = p.decode(raw)
                        body.received_at = at + 0.04 * i
                        link.events.put(("frame", body))
                view.pump()

            first = [4120, 4120, 4121, 4116, 4220, 4117, 4121, 4127, 4122, 4131, 4125, 4122, 4123, 4124][:p.CELLS]
            cell_set(254, first, 1700000000.0, again=True)
            cell_set(255, [mv + 1 for mv in first], 1700000002.0, skip=(1,))  # a frame lost: no row
            cell_set(0, [0] + first[1:], 1700000004.0)                        # wire 1 open
            view.csv_button.invoke()
            with (Path(tmp) / "charge-cells.csv").open(encoding="utf-8-sig", newline="") as file:
                cells = list(csv.DictReader(file))
            assert len(cells) == 2  # each whole set once
            a, b = cells
            assert [int(a[f"cell_{n}_mv"]) for n in range(1, p.CELLS + 1)] == first and f"cell_{p.CELLS + 1}_mv" not in a
            assert a["received_utc"].startswith("2023-11-14T22:13:20.000") and a["set_seq"] == "254" and a["missed_sets"] == ""
            assert (a["min_mv"], a["max_mv"], a["spread_mv"], a["lowest_cell"], a["highest_cell"]) == ("4116", "4220", "104", "4", "5")
            assert a["sum_mv"] == str(sum(first)) and a["pack_mv"] == "49580" and a["die_c"] == "25.1"
            assert b["received_utc"].startswith("2023-11-14T22:13:24.000") and b["missed_sets"] == "1"
            assert b["cell_1_mv"] == "" and b["sum_mv"] == "" and b["min_mv"] == "4116"
            with path.open(encoding="utf-8-sig", newline="") as file:
                rows = list(csv.DictReader(file))
            assert rows[0]["event"] == "recording_started" and rows[0]["device"] == "AA:BB"
            assert any(r["event"] == "device_info" for r in rows)
            rows = [r for r in rows if r["raw_hex"] in ("", wire.hex())]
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


def test_calibration_points_link():
    """The points go one by one, then the fit, then the submit; a refused fit names its point and submits nothing."""
    from bms_dashboard.link import BmsLink, CommandError
    link = BmsLink()
    try:
        sent, bad = [], [0xFF]

        async def answer(payload):
            sent.append(bytes(payload))
            extra = struct.pack("<4BHH", 1, 0, 10, bad[0], 1100, 917) + bytes(8)
            return p.Ack(payload[0], 3 if payload[0] == 0x23 and payload[1] == 2 and bad[0] != 0xFF else 0, extra)

        link._send_locked, link._check_client = answer, lambda client: None
        cal = link.calibrate_points([(10.0, 12.0), (-20.0, -21.0)]).result(5)
        assert cal.staged_shunt_x10 == 917
        assert sent == [bytes((0x23, 1, 0, 0)) + struct.pack("<hh", 1000, 1200),
                        bytes((0x23, 1, 1, 0)) + struct.pack("<hh", -2000, -2100),
                        bytes((0x23, 2, 2, 0)), bytes((0x1A, 1, 0, 0))]
        sent.clear()
        bad[0] = 1
        try:
            link.calibrate_points([(10.0, 12.0), (-20.0, -30.0)]).result(5)
            raise AssertionError("a refused fit must not be submitted")
        except CommandError as exc:
            assert "30 A" in str(exc)
        assert sent[-1] == bytes((0x23, 2, 2, 0))
        bad[0] = 0xFF
        sent.clear()
        link.calibrate_points([]).result(5)
        assert sent == [bytes((0x23, 3, 0, 0)), bytes((0x1A, 1, 0, 0))]
    finally:
        link.close()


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


def full_record(seq, faults, epoch, cells=(3301, 3302, 3303), ntcs=(250, -450, 260, 200, 1400, -5), cycles=0,
                cleared=(0, 0, 0)):
    channels = list(cells) + [p.NO_CELL] * (16 - len(cells))
    raw = struct.pack("<IIII16H6hhHHHh3sBBBBB2xIIHH2x", seq, epoch, faults, faults, *channels, *ntcs, -1234, 990,
                      0x0208, 0x1234, 315, bytes((4, 0x40, 2)), 4, 0, 0, 1, 0x2B, cycles, *cleared)
    raw += struct.pack("<H", p.crc16_ccitt(raw))
    return p.log_record(raw)


def one_fault(seq, fault, epoch, snapshot, state=3, cycles=57, cleared=0):
    raw = struct.pack("<IIHBB28sIH", seq, epoch, cycles, fault, 0x50 | state, snapshot, cleared, 0)
    return p.log_record(raw + struct.pack("<H", p.crc16_ccitt(raw)))


def test_excel_export():
    from bms_dashboard.fault_export import export_fault_log
    from openpyxl import load_workbook
    root = tk.Tk()
    root.withdraw()
    opened = []
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp) / "out" / "log.xlsx"
        try:
            link = FakeLink()
            link.records = {1: record(1, 1 << 15), 2: full_record(2, 1 << 1, 1700000000, cleared=(1700000152, 3320, 3305)),
                            3: full_record(3, 1 << 3, 1700000600, cells=(3001,) * 14)}
            view = Dashboard(root, link, confirm=lambda *_: True, opener=opened.append,
                             export_path=lambda device: target)
            view._export_now()  # nothing read yet: no file
            assert not target.exists()
            link.events.put(("scan", "AA:BB", "VouwlBatt", -60, None))
            view.pump()
            view.toggle_connection()
            view.pump()
            view.pump()
            view.export_log()  # reads the whole log, then writes and opens the workbook
            for _ in range(5):
                view.pump()
            assert opened == [target] and target.exists()
        finally:
            root.destroy()
        book = load_workbook(target)
        sheet = book["Fault log"]
        rows = list(sheet.iter_rows(values_only=True))
        head = rows[0]
        assert head[:5] == ("#", "When (local)", "Time", "Record", "New faults")
        assert [f"Cell {i} V" for i in range(1, 15)] == list(head[12:26]) and "Cell 15 V" not in head
        col = {name: i for i, name in enumerate(head)}
        newest, middle, oldest = rows[1:4]
        assert (newest[0], middle[0], oldest[0]) == (3, 2, 1)
        assert newest[col["Record"]] == "full snapshot" and newest[col["Cell 14 V"]] == 3.001
        assert middle[col["Cell 3 V"]] == 3.303 and middle[col["Cell 4 V"]] is None
        assert middle[col["NTC1 °C"]] == 25.0 and middle[col["NTC2 °C"]] == "open" and middle[col["NTC5 °C"]] == "short"
        assert middle[col["NTC6 °C"]] == -0.5 and middle[col["Current A"]] == -12.34
        assert middle[col["Min NTC °C"]] == -0.5 and middle[col["Max NTC °C"]] == 26.0
        assert middle[col["Spread mV"]] == 2 and middle[col["New faults"]] == "Cell undervoltage"
        assert middle[col["When (local)"]] == datetime.fromtimestamp(1700000000) and middle[col["CRC"]] == "ok"
        assert middle[col["Cleared (local)"]] == datetime.fromtimestamp(1700000152) and middle[col["Lasted s"]] == 152
        assert middle[col["Max cell at clear V"]] == 3.32 and newest[col["Cleared (local)"]] is None
        single = one_fault(4, 0, 1700001200, struct.pack("<14H", 4401, 4210, *[p.NO_CELL] * 12), cleared=1700001260)
        amps = one_fault(5, 3, 1700001300, struct.pack("<i", -118300))
        target2 = export_fault_log([single, amps], Path(tmp) / "new.xlsx")
        two = list(load_workbook(target2)["Fault log"].iter_rows(values_only=True))
        col2 = {name: i for i, name in enumerate(two[0])}
        assert two[2][col2["Record"]] == "one fault" and two[2][col2["Pack state"]] == "Charge" and two[2][col2["Cycle"]] == 57
        assert two[2][col2["Cell 1 V"]] == 4.401 and two[2][col2["Spread mV"]] == 191 and two[2][col2["Lasted s"]] == 60
        assert two[2][col2["Current A"]] is None and two[2][col2["NTC1 °C"]] is None and two[2][col2["CRC"]] == "ok"
        assert two[1][col2["Current A"]] == -118.3 and two[1][col2["Cell 1 V"]] is None and two[1][col2["Min cell V"]] is None
        assert oldest[col["Record"]] == "older firmware: min/max only" and oldest[col["Cell 1 V"]] is None
        assert oldest[col["Time"]] == "clock was not set" and oldest[col["Min cell V"]] == 3.3
        board = dict(book["Board"].iter_rows(values_only=True))
        assert board["Records in this file"] == 3 and board["Firmware"] == "0.4.0 · protocol 2"


def test_custom_ocv_commands():
    pts = [2800 + (i * 50) for i in range(21)]
    cmds = p.custom_ocv_write_commands(pts)
    assert len(cmds) == 3 and len(cmds[0]) == 20 and len(cmds[1]) == 20 and len(cmds[2]) == 14
    assert cmds[0][:4] == b"\x20\x00\x08\x00" and cmds[1][:4] == b"\x20\x01\x08\x00" and cmds[2][:4] == b"\x20\x02\x05\x00"
    assert p.custom_ocv_save_command() == b"\x20\x03\x00\x00"
    assert p.custom_ocv_read_command() == b"\x20\x10\x00\x00"
    frame2 = struct.pack("<BBBB5H6x", 0xB6, 1, 2, 5, *pts[16:21])
    assert p.decode_custom_ocv_page(frame2) == (2, pts[16:21])


if __name__ == "__main__":
    test_layouts_match_firmware(1)
    test_layouts_match_firmware(2)
    test_commands_and_frames()
    test_custom_ocv_commands()
    test_dashboard_view()
    test_excel_export()
    test_current_calibration_pair()
    test_calibration_points_link()
    print("Dashboard protocol, layout cross-check and view tests passed")
