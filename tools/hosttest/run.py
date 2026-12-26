"""Build and run native firmware tests outside the CCS source tree."""
import base64
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

here = Path(__file__).resolve().parent
root = here.parents[1]


def together(commands):
    """Run independent commands side by side, four at a time; print each output whole and stop on a failure."""
    def one(command):
        return subprocess.run(command, capture_output=True, text=True)

    with ThreadPoolExecutor(4) as pool:
        for command, done in zip(commands, pool.map(one, commands)):
            sys.stdout.write(done.stdout)
            sys.stderr.write(done.stderr)
            done.check_returncode()
            print(f"{Path(str(command[1])).name if len(command) > 1 else command[0]} passed")


with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "thresholds.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                    "-I", str(root), "-x", "c", str(here / "thresholds.test"),
                    str(root / "5_Storage/bms_thresholds.c"), "-o", str(exe)], check=True)
    subprocess.run([exe], check=True)
    print("Threshold persistence tests passed")
    afe = Path(tmp) / "afe.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBMS_AFE_OTP_PROVISION=0", "-I", str(here),
                    "-I", str(root), "-x", "c", str(here / "afe.test"),
                    str(root / "2_AFE_Layer/bq76952_sm.c"), str(root / "5_Storage/bms_thresholds.c"),
                    str(root / "5_Storage/bms_current_cal.c"),
                    "-o", str(afe)], check=True)
    afe_runs = []
    for scenario in ("cadence", "nack", "timeout", "stuck", "held", "busy", "arb", "wedge", "boot_held", "wake_nack", "wake_ignored", "checksum", "mismatch", "persistent", "cfg_retry", "sealed", "por", "timing", "cfg_coexist",
                     "reg2", "reg2_no_reg1", "reg2_settle", "reg2_up", "reg2_offv", "reg2_sealed", "reg2_reg1", "reg2_voltage",
                     "reg2_cfg", "reg2_por", "reg2_nack", "reg2_nack2", "reg2_expire", "lowpower", "storage", "balance", "overcurrent", "glitch"):
        afe_runs.append([str(afe), scenario])
    together(afe_runs)
    # Everything below builds its own files: run it side by side, four at a time.
    jobs = []

    @jobs.append
    def _():
        # PACK gain calibration is compiled out by default: test it switched on, so it can be brought back.
        cal = Path(tmp) / "afe_cal.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBMS_AFE_OTP_PROVISION=0",
                        "-DBMS_PACK_GAIN_CAL_ENABLED=1", "-I", str(here), "-I", str(root), "-x", "c", str(here / "afe.test"),
                        str(root / "2_AFE_Layer/bq76952_sm.c"), str(root / "5_Storage/bms_thresholds.c"),
                        str(root / "5_Storage/bms_current_cal.c"),
                        "-o", str(cal)], check=True)
        for scenario in ("pack_cal", "timing", "cfg_coexist"):
            subprocess.run([cal, scenario], check=True)
            print(f"AFE with pack calibration: {scenario} passed")

    @jobs.append
    def _():
        # Regulator OTP provisioning images (BMS_AFE_OTP_PROVISION 1 trial, 2 burn).
        for level, scenarios in ((1, ("otp_trial", "otp_reg1only", "otp_done", "otp_nopor", "otp_unsealed",
                                      "otp_sealed", "otp_held", "otp_checkfail", "otp_midfail", "otp_late")),
                                 (2, ("otp_burn", "otp_burn_nack", "otp_burn_done", "otp_burn_checkfail",
                                      "otp_nopor", "otp_held", "otp_midfail", "otp_burn_late"))):
            otp = Path(tmp) / f"afe_otp{level}.exe"
            subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", f"-DBMS_AFE_OTP_PROVISION={level}",
                            "-I", str(here), "-I", str(root), "-x", "c", str(here / "afe.test"),
                            str(root / "2_AFE_Layer/bq76952_sm.c"), str(root / "5_Storage/bms_thresholds.c"),
                        str(root / "5_Storage/bms_current_cal.c"),
                            "-o", str(otp)], check=True)
            for scenario in scenarios:
                subprocess.run([otp, scenario], check=True)
                print(f"AFE OTP {'trial' if level == 1 else 'burn'} {scenario} passed")

    @jobs.append
    def _():
        # The normal image has no OTP code at all.
        normal = Path(tmp) / "afe_normal.o"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBMS_AFE_OTP_PROVISION=0", "-I", str(here), "-I", str(root), "-c",
                        str(root / "2_AFE_Layer/bq76952_sm.c"), "-o", str(normal)], check=True)
        symbols = subprocess.run(["nm", str(normal)], check=True, capture_output=True, text=True).stdout
        assert "otp" not in symbols.lower(), "OTP code compiled into the normal image"
        print("Normal image: no OTP symbols")

    @jobs.append
    def _():
        find = Path(tmp) / "find.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBMS_SOC_DISPLAY_UART=0", "-I", str(here),
                        "-I", str(root), "-x", "c", str(here / "find.test"),
                        str(root / "6_SOC_Indicator/bms_find.c"), "-o", str(find)], check=True)
        subprocess.run([find], check=True)

    @jobs.append
    def _():
        buzzer = Path(tmp) / "buzzer.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                        "-I", str(root), "-x", "c", str(here / "buzzer.test"),
                        str(root / "6_SOC_Indicator/bms_buzzer.c"), "-o", str(buzzer)], check=True)
        subprocess.run([buzzer], check=True)

    @jobs.append
    def _():
        faultlog = Path(tmp) / "faultlog.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                        "-I", str(root), "-x", "c", str(here / "faultlog.test"),
                        str(root / "5_Storage/bms_fault_log.c"), "-o", str(faultlog)], check=True)
        subprocess.run([faultlog], check=True)
        print("Fault log wear, merge, wrap, reboot and damage tests passed")

    @jobs.append
    def _():
        for dummy_flag in (1, 0):
            flightlog = Path(tmp) / f"flightlog_{dummy_flag}.exe"
            subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", f"-DBMS_FLIGHT_LOG_DUMMY={dummy_flag}",
                            "-I", str(here), "-I", str(root), "-x", "c", str(here / "flightlog.test"),
                            str(root / "5_Storage/bms_flight_log.c"), "-o", str(flightlog)], check=True)
            subprocess.run([flightlog], check=True)
        print("Flight log dummy seeding, persistence, dedup, wrap and CRC tests passed")

    @jobs.append
    def _():
        # Disabled-flags builds: optional SW1/SOC test commands must compile out cleanly when BMS_SW1_TEST_CMD_ENABLED=0.
        fl_dis_obj = Path(tmp) / "faultlog_dis.o"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-I", str(here), "-I", str(root), "-c", str(root / "5_Storage/bms_fault_log.c"),
                        "-o", str(fl_dis_obj)], check=True)
        fl_syms = subprocess.run(["nm", str(fl_dis_obj)], check=True, capture_output=True, text=True).stdout
        assert "injectdummy" not in fl_syms.lower(), "Dummy fault injection still present in bms_fault_log.c"
        socd_dis_obj = Path(tmp) / "socdisplay_dis.o"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBMS_SW1_TEST_CMD_ENABLED=0",
                        "-DBMS_SOC_DISPLAY_UART=1", "-DCONFIG_UART2_SOC=0", "-DCONFIG_GPIO_UART2_SOC_TX=20",
                        "-I", str(here), "-I", str(root), "-c", str(root / "6_SOC_Indicator/bms_soc_display.c"),
                        "-o", str(socd_dis_obj)], check=True)
        socd_syms = subprocess.run(["nm", str(socd_dis_obj)], check=True, capture_output=True, text=True).stdout
        assert "triggertest" not in socd_syms.lower(), "SOC test trigger compiled in when disabled"
        core_dis_obj = Path(tmp) / "core_dis.o"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBMS_SW1_TEST_CMD_ENABLED=0",
                        "-I", str(here), "-I", str(root), "-c", str(root / "2_AFE_Layer/bms_core.c"),
                        "-o", str(core_dis_obj)], check=True)
        core_syms = subprocess.run(["nm", str(core_dis_obj)], check=True, capture_output=True, text=True).stdout
        assert "triggersw1confirm" not in core_syms.lower(), "SW1 GUI confirm compiled in when disabled"
        assert "requeststorage" in core_syms.lower(), "Storage command (0x1E 03) must be in every build, not only test builds"
        print("Disabled-flag build checks (SW1/SOC test commands omitted cleanly, dummy removed, storage kept) passed")

    @jobs.append
    def _():
        for pid, pname in ((1, "IBIS"), (2, "Falcon"), (3, "Merlin")):
            advertise = Path(tmp) / f"advertise_{pid}.exe"
            subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", f"-DBMS_PRODUCT_ID={pid}",
                            "-I", str(here), "-I", str(root), "-x", "c", str(here / "advertise.test"),
                            str(root / "3_BLE/bms_advertise.c"), "-o", str(advertise)], check=True)
            subprocess.run([advertise], check=True)
        print("Advertising payload (format 5, all 3 Product IDs) and prepare/load protocol tests passed")

    @jobs.append
    def _():
        socd = Path(tmp) / "socdisplay.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here), "-I", str(root),
                        "-DBMS_SOC_DISPLAY_UART=1", "-DCONFIG_UART2_SOC=0", "-DCONFIG_GPIO_UART2_SOC_TX=20",
                        "-x", "c", str(here / "socdisplay.test"), str(root / "6_SOC_Indicator/bms_soc_display.c"),
                        str(root / "6_SOC_Indicator/indicator/protocol_build.c"), "-o", str(socd)], check=True)
        subprocess.run([socd], check=True)
        print("SOC display UART message, boot, refresh, timeout and regulator tests passed")

    @jobs.append
    def _():
        current_cal = Path(tmp) / "current_cal.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here), "-I", str(root),
                        "-x", "c", str(here / "current_cal.test"), str(root / "5_Storage/bms_current_cal.c"),
                        "-o", str(current_cal)], check=True)
        subprocess.run([current_cal], check=True)
        print("Multi-point current calibration fit, correction, storage and refusal tests passed")

    @jobs.append
    def _():
        config = Path(tmp) / "config.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBMS_CFG_REQUIRE_SW1_CONFIRM=0", "-I", str(here), "-I", str(root),
                        "-x", "c", str(here / "config.test"), str(root / "5_Storage/bms_config.c"),
                        str(root / "5_Storage/bms_current_cal.c"),
                        str(root / "5_Storage/bms_thresholds.c"), "-o", str(config)], check=True)
        subprocess.run([config], check=True)
        config_sw1 = Path(tmp) / "config_sw1.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBMS_CFG_REQUIRE_SW1_CONFIRM=1",
                        "-I", str(here), "-I", str(root), "-x", "c", str(here / "config.test"),
                        str(root / "5_Storage/bms_config.c"), str(root / "5_Storage/bms_thresholds.c"),
                        str(root / "5_Storage/bms_current_cal.c"), "-o", str(config_sw1)], check=True)
        subprocess.run([config_sw1], check=True)
        print("Configuration record staging, direct/SW1 confirmation, ranges and NV slot tests passed")

    @jobs.append
    def _():
        core = Path(tmp) / "core.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here), "-I", str(root),
                        "-x", "c", str(here / "core.test"), str(root / "2_AFE_Layer/bms_core.c"),
                        str(root / "5_Storage/bms_thresholds.c"), "-o", str(core)], check=True)
        subprocess.run([core], check=True)
        print("Core clock planning: 10 ms awake, one-shot waits in low power, SW1 and link wake-up passed")

    @jobs.append
    def _():
        model_dir = root / "4_Models/generated" / "soc_v003"
        models = Path(tmp) / "models.exe"
        subprocess.run(["gcc", "-O1", "-std=c11", "-Wall", "-Wextra", "-DBMS_MODELS_DEBUG", "-I", str(root),
                        "-x", "c", str(here / "models.test"), str(root / "4_Models/bms/bms_models.c"),
                        str(root / "4_Models/bms/bms_chart.c"), str(root / "4_Models/bms/bms_ocv.c"),
                        str(root / "4_Models/bms/bms_soc_current.c"), str(root / "4_Models/bms/bms_lipo.c"),
                        *map(str, sorted(model_dir.glob("*.c"))),
                        "-lm", "-o", str(models)], check=True)
        subprocess.run([models], check=True)
        for before in ("near", "far", "none"):  # the SOC over a power cycle
            subprocess.run([models, before], check=True)
        print("State chart and SOC tests passed")

    @jobs.append
    def _():
        usage = Path(tmp) / "usage.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                        "-I", str(root), "-x", "c", str(here / "usage.test"),
                        str(root / "5_Storage/bms_usage.c"), "-o", str(usage)], check=True)
        subprocess.run([usage], check=True)
        print("Usage checkpoint and RTC rollover tests passed")

    @jobs.append
    def _():
        # bms_telemetry.c needs the whole BLE stack: take the functions under test out of it.
        source = (root / "3_BLE/bms_telemetry.c").read_text(encoding="utf-8")
        part = re.findall(r"^#define BMS_TLM_(?:OK|ERR|PW|CMD_LEN|CFG_WINDOW)\w*[^\n]*\n", source, re.M)
        for name in (r"static uint8_t BmsTlm_StageThresholds", r"static bool BmsTlm_PasswordMatches",
                     r"static uint8_t BmsTlm_DefaultsCommand", r"void BmsTelemetry_ServiceConfig"):
            part.append(re.search(rf"^{name}\([^;{{]*\)\n\{{.*?^\}}\n", source, re.M | re.S)[0])
        folder = Path(tmp) / "password"
        folder.mkdir()
        (folder / "telemetry_part.h").write_text("".join(part), encoding="utf-8")
        password = folder / "password.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(folder), "-I", str(here),
                        "-I", str(root), "-x", "c", str(here / "password.test"),
                        str(root / "5_Storage/bms_config.c"), str(root / "5_Storage/bms_current_cal.c"),
                        str(root / "5_Storage/bms_thresholds.c"), "-o", str(password)], check=True)
        subprocess.run([password], check=True)
        print("Threshold reset password tests passed")

    @jobs.append
    def _():
        timer = Path(tmp) / "telemetry_clock.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                        "-I", str(root), "-x", "c", str(here / "telemetry_clock.test"),
                        "-o", str(timer)], check=True)
        subprocess.run([timer], check=True)
        print("BLE telemetry timer cadence and queue coalescing tests passed")

    @jobs.append
    def _():
        tlm_filter = Path(tmp) / "tlm_filter.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(root),
                        "-x", "c", str(here / "tlm_filter.test"), "-o", str(tlm_filter)], check=True)
        subprocess.run([tlm_filter], check=True)

    @jobs.append
    def _():
        guard = Path(tmp) / "link_guard.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(root),
                        "-x", "c", str(here / "link_guard.test"), "-o", str(guard)], check=True)
        subprocess.run([guard], check=True)

    @jobs.append
    def _():
        recovery = Path(tmp) / "recovery.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(root),
                        "-x", "c", str(here / "recovery.test"), "-o", str(recovery)], check=True)
        subprocess.run([recovery], check=True)

    @jobs.append
    def _():
        scheduler = Path(tmp) / "scheduler.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                        "-I", str(root), "-x", "c", str(here / "scheduler.test"),
                        str(root / "1_Init/bms_scheduler.c"), "-o", str(scheduler)], check=True)
        subprocess.run([scheduler], check=True)
        print("Bare-metal RTC scheduler, rollover, and ClockP tests passed")

    @jobs.append
    def _():
        keystore = Path(tmp) / "keystore.exe"
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DKEY_STORE_HOST_TEST", "-DOADSIG_HOST_TEST",
                        "-I", str(here), "-I", str(root), "-I", str(root / "3_BLE/Security"),
                        "-x", "c", str(here / "keystore.test"), str(root / "3_BLE/Security/key_storage.c"),
                        str(root / "3_BLE/Security/key_rotation.c"), "-o", str(keystore)], check=True)
        subprocess.run([keystore], check=True)
        # The keys compiled in are the ones the updater checks against.
        for header, pem in (("public_key_bytes.h", "public_p256.pem"), ("root_public_key.h", "root_public_key.pem")):
            text = (root / "3_BLE/Security" / header).read_text(encoding="utf-8")
            compiled = bytes(int(b, 16) for b in re.findall(r"0x([0-9a-f]{2}),", text[text.index("[64] ="):]))
            der = base64.b64decode("".join((root / "tools" / pem).read_text().splitlines()[1:-1]))
            assert len(der) == 91 and compiled == der[27:], f"{header} and tools/{pem} hold different keys"
        print("Signing keys in the firmware match tools/*.pem")

    with ThreadPoolExecutor(4) as pool:
        for done in [pool.submit(job) for job in jobs]:
            done.result()

    together([[sys.executable, str(here / name)] for name in (
        "test_dashboard.py", "test_dashboard_live.py", "test_dashboard_protection.py", "test_compact_gui.py",
        "test_dashboard_testing.py")])
