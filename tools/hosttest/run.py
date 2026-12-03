"""Build and run native firmware tests outside the CCS source tree."""
from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
bms = here.parents[1] / "bms"
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "thresholds.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                    "-I", str(bms), "-x", "c", str(here / "thresholds.test"),
                    str(bms / "bms_thresholds.c"), "-o", str(exe)], check=True)
    subprocess.run([exe], check=True)
    print("Threshold persistence tests passed")
    afe = Path(tmp) / "afe.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                    "-I", str(bms), "-x", "c", str(here / "afe.test"),
                    str(bms / "bq76952_sm.c"), str(bms / "bms_thresholds.c"),
                    "-o", str(afe)], check=True)
    for scenario in ("nack", "timeout", "stuck", "held", "busy", "arb", "wedge", "boot_held", "wake_nack", "wake_ignored", "checksum", "mismatch", "persistent", "sealed", "por",
                     "reg2", "reg2_up", "reg2_offv", "reg2_sealed", "reg2_reg1", "reg2_voltage",
                     "reg2_cfg", "reg2_por", "reg2_nack", "reg2_nack2", "reg2_expire", "lowpower"):
        subprocess.run([afe, scenario], check=True)
        print(f"AFE {scenario} passed")
    faultlog = Path(tmp) / "faultlog.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                    "-I", str(bms), "-x", "c", str(here / "faultlog.test"),
                    str(bms / "bms_fault_log.c"), "-o", str(faultlog)], check=True)
    subprocess.run([faultlog], check=True)
    print("Fault log wear, merge, wrap, reboot and damage tests passed")
    advertise = Path(tmp) / "advertise.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                    "-I", str(bms), "-x", "c", str(here / "advertise.test"),
                    str(bms / "bms_advertise.c"), "-o", str(advertise)], check=True)
    subprocess.run([advertise], check=True)
    print("Advertising payload and prepare/load protocol tests passed")
    socd = Path(tmp) / "socdisplay.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here), "-I", str(bms),
                    "-DBMS_SOC_DISPLAY_UART=1", "-DCONFIG_UART2_SOC=0", "-DCONFIG_GPIO_UART2_SOC_TX=20",
                    "-x", "c", str(here / "socdisplay.test"), str(bms / "bms_soc_display.c"),
                    str(bms / "indicator" / "protocol_build.c"), "-o", str(socd)], check=True)
    subprocess.run([socd], check=True)
    print("SOC display UART message, boot, refresh, timeout and regulator tests passed")
    config = Path(tmp) / "config.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here), "-I", str(bms),
                    "-x", "c", str(here / "config.test"), str(bms / "bms_config.c"),
                    str(bms / "bms_thresholds.c"), "-o", str(config)], check=True)
    subprocess.run([config], check=True)
    print("Configuration record staging, SW1 confirmation, ranges and NV slot tests passed")
    core = Path(tmp) / "core.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here), "-I", str(bms),
                    "-x", "c", str(here / "core.test"), str(bms / "bms_core.c"),
                    str(bms / "bms_thresholds.c"), "-o", str(core)], check=True)
    subprocess.run([core], check=True)
    print("Core clock planning: 10 ms awake, one-shot waits in low power, SW1 and link wake-up passed")
    model_dir = bms.parent / "generated" / "soc_v003"
    models = Path(tmp) / "models.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-I", str(bms),
                    "-x", "c", str(here / "models.test"), str(bms / "bms_models.c"),
                    str(bms / "bms_chart.c"), *map(str, sorted(model_dir.glob("*.c"))),
                    "-lm", "-o", str(models)], check=True)
    subprocess.run([models], check=True)
    print("State chart and SOC tests passed")
    usage = Path(tmp) / "usage.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                    "-I", str(bms), "-x", "c", str(here / "usage.test"),
                    str(bms / "bms_usage.c"), "-o", str(usage)], check=True)
    subprocess.run([usage], check=True)
    print("Usage checkpoint and RTC rollover tests passed")
    timer = Path(tmp) / "telemetry_clock.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(here),
                    "-I", str(bms), "-x", "c", str(here / "telemetry_clock.test"),
                    "-o", str(timer)], check=True)
    subprocess.run([timer], check=True)
    print("BLE telemetry timer cadence and queue coalescing tests passed")
    guard = Path(tmp) / "link_guard.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(bms),
                    "-x", "c", str(here / "link_guard.test"), "-o", str(guard)], check=True)
    subprocess.run([guard], check=True)
    recovery = Path(tmp) / "recovery.exe"
    subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(bms),
                    "-x", "c", str(here / "recovery.test"), "-o", str(recovery)], check=True)
    subprocess.run([recovery], check=True)
    subprocess.run([sys.executable, str(here / "test_dashboard.py")], check=True)
