"""Build BMS_TESTER_PACKAGE from the validated Release build (see docs/BMS_TESTER_HANDOVER_GUIDE.md).

    python tools/make_tester_package.py [--out ..\\BMS_TESTER_PACKAGE]

Refuses to package unless tools/check_nvm_layout.py passes (HEX made from this OUT,
nothing programmed in the NV pages) and the working tree has no uncommitted firmware changes.
"""
from datetime import datetime, timezone
from pathlib import Path
import argparse
import hashlib
import os
import re
import shutil
import stat
import subprocess
import sys
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
# The CCS project name: CCS names every output file after it.
NAME = ET.parse(ROOT / ".project").findtext("name")
DOCS = ["BMS_TESTER_HANDOVER_GUIDE.md", "BMS_FIRMWARE_ARCHITECTURE_AND_DEBUG_GUIDE.md",
        "BLE_COMMUNICATION_PROTOCOL.md", "BLE_AUDIT_REPORT.md", "MEMORY_AND_NVM_REPORT.md",
        "SYSCONFIG_HARDWARE_CHECK.md", "FIRMWARE_VALIDATION_REPORT.md", "TIMING.md"]


def clear(folder):
    """Empty a previous package in place. Files must go (no stale image may
    survive); an empty folder that another program keeps open may stay."""
    if not folder.exists():
        return
    for path in sorted(folder.rglob("*"), key=lambda p: len(p.parts), reverse=True):
        os.chmod(path, stat.S_IWRITE | stat.S_IREAD | (stat.S_IEXEC if path.is_dir() else 0))
        if path.is_dir():
            try:
                path.rmdir()
            except OSError:
                if any(path.iterdir()):
                    raise
        else:
            path.unlink()
    leftovers = [p for p in folder.rglob("*") if p.is_file()]
    if leftovers:
        sys.exit(f"Could not clear the old package: {leftovers}")


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def git(*args):
    return subprocess.run(["git", *args], cwd=ROOT, check=True, capture_output=True, text=True).stdout.strip()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", default=str(ROOT.parent / "BMS_TESTER_PACKAGE"))
    parser.add_argument("--objcopy", help="tiarmobjcopy (default: from the Release makefile)")
    args = parser.parse_args()

    dirty = [line for line in git("status", "--porcelain").splitlines()
             if re.search(r"\.(c|h|cmd|syscfg)$", line)]
    if dirty:
        sys.exit("Uncommitted firmware changes; commit them and rebuild first:\n" + "\n".join(dirty))
    check = [sys.executable, str(ROOT / "tools" / "check_nvm_layout.py")]
    if args.objcopy:
        check += ["--objcopy", args.objcopy]
    subprocess.run(check, check=True)
    built = (ROOT / "Release" / f"{NAME}.out").stat().st_mtime
    sources = [ROOT / f for f in git("ls-files").splitlines() if re.search(r"\.(c|h|cmd|syscfg)$", f)
               and not f.startswith("tools/")]
    newer = [str(f.relative_to(ROOT)) for f in sources if f.exists() and f.stat().st_mtime > built]
    if newer:
        sys.exit(f"Release/{NAME}.out is older than: " + ", ".join(newer) + ". Rebuild first.")

    version = (ROOT / "1_Init" / "bms_version.h").read_text()
    parts = [re.search(rf"BMS_FW_VERSION_{k}\s+\((\d+)u\)", version)[1] for k in ("MAJOR", "MINOR", "PATCH")]
    protocol = re.search(r"BMS_TLM_PROTOCOL\s+\((\d+)u\)", version)[1]
    fw = ".".join(parts)

    out = Path(args.out)
    clear(out)
    firmware, dashboard, docs = out / "Firmware", out / "Dashboard", out / "Documentation"
    for folder in (firmware, dashboard, docs):
        folder.mkdir(parents=True, exist_ok=True)

    hex_file, out_file = firmware / f"BMS_Firmware_{fw}.hex", firmware / f"BMS_Firmware_{fw}.out"
    shutil.copy2(ROOT / "Release" / f"{NAME}.hex", hex_file)
    shutil.copy2(ROOT / "Release" / f"{NAME}.out", out_file)
    (firmware / "Firmware_Version.txt").write_text(
        f"Firmware {fw}, telemetry protocol {protocol}\n"
        f"Git branch {git('rev-parse', '--abbrev-ref', 'HEAD')}, commit {git('rev-parse', 'HEAD')}\n"
        f"Target CC2340R52E0RKPR (CC2340R5, 36 KiB SRAM), SDK 9.23.00.27, TI Clang 5.1.1, Release\n"
        f"Built {datetime.fromtimestamp(built, timezone.utc).isoformat()}\n"
        f"SHA-256 {hex_file.name}: {sha256(hex_file)}\n"
        f"SHA-256 {out_file.name}: {sha256(out_file)}\n"
        "HEX checked against the OUT and the NV reservation by tools/check_nvm_layout.py.\n")

    shutil.copytree(ROOT / "tools" / "bms_dashboard", dashboard / "bms_dashboard",
                    ignore=shutil.ignore_patterns("__pycache__"), dirs_exist_ok=True)
    shutil.copy2(ROOT / "tools" / "bms_compact_cli.py", dashboard / "bms_compact_cli.py")
    (dashboard / "requirements.txt").write_text("bleak==3.0.0\n")
    (dashboard / "README.md").write_text(
        "# VouwlBatt BMS dashboard\n\n"
        "Windows 10/11, Bluetooth LE adapter, Python 3.10+ (tested 3.11) with Tk.\n\n"
        "```\npython -m pip install -r requirements.txt\npython bms_dashboard\n```\n\n"
        "On the Overview page, Start CSV records the session. See ../Documentation/TIMING.md for model inputs and timing.\n"
        "Command-line logger: `python bms_compact_cli.py --seconds 3600`.\n"
        "See ../Documentation/BMS_TESTER_HANDOVER_GUIDE.md.\n")

    for name in DOCS:
        shutil.copy2(ROOT / "docs" / name, docs / name)
    print(f"Tester package for firmware {fw} written to {out}")


if __name__ == "__main__":
    main()
