"""Check the SRAM of the selected device, flash reservations and every programmed Intel HEX data record."""
from pathlib import Path
import argparse
import shutil
import struct
import subprocess
import tempfile
import re
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
# The CCS project name: CCS names every output file after it.
NAME = ET.parse(ROOT / ".project").findtext("name")
NON_OAD_BASE = 0x73000
OAD_DUAL_IMAGE_BASE = 0x76000
PAGE = 0x800
COUNT = 6
FLASH_END = 0x80000
SRAM_BASE = 0x20000000
KEPT_RAM = 0x20007000  # .TI.noinit: outside the bootloader's data (up to 0x20002721) and stack (from 0x20008000)
# The device the CCS project selects: 12S board CC2340R52 (SDK target CC2340R5), 14S board CC2340R53.
DEVICES = {"CC2340R5": 36 * 1024, "CC2340R53": 64 * 1024}
DEVICE = re.search(r"DEVICE_CONFIGURATION_ID=Cortex M\.(\w+)", (ROOT / ".cproject").read_text(encoding="utf-8"))[1]
SRAM_SIZE = DEVICES[DEVICE]
SRAM_END = SRAM_BASE + SRAM_SIZE
KEY_STORE = 0x7F000  # to the end of the flash


def check_sram(genmap, layout, image, vector_base):
    """Catch output for the other device, even when all allocations fit."""
    for name, expected in (("RAM0_BASE", SRAM_BASE), ("RAM0_SIZE", SRAM_SIZE),
                           ("FLASH0_BASE", 0), ("FLASH0_SIZE", FLASH_END)):
        macro = re.search(rf"^#define ti_utils_build_GenMap_{name}\s+(0x[\da-fA-F]+)$", genmap, re.M)
        if not macro or int(macro[1], 16) != expected:
            raise ValueError(f"{DEVICE} requires SysConfig {name} = {expected:#x}")

    row = re.search(r"^\s*SRAM\s+([\da-fA-F]+)\s+([\da-fA-F]+)\s+([\da-fA-F]+)\s+([\da-fA-F]+)\s", layout, re.M)
    if not row:
        raise ValueError("missing SRAM region in linker map")
    base, size, used, unused = (int(x, 16) for x in row.groups())
    if (base, size) != (SRAM_BASE, SRAM_SIZE) or used + unused != SRAM_SIZE:
        raise ValueError(f"unexpected {DEVICE} linker SRAM region or usage")

    # This project's linker places .stack HIGH at the top of physical SRAM.
    stack = re.search(r"^\.stack\s+\d+\s+([\da-fA-F]+)\s+([\da-fA-F]+)\s", layout, re.M)
    if not stack:
        raise ValueError("missing .stack section in linker map")
    stack_base, stack_size = (int(x, 16) for x in stack.groups())
    if stack_base < SRAM_BASE or not stack_size or stack_base + stack_size != SRAM_END:
        raise ValueError(f"expected .stack at the top of {DEVICE} SRAM")
    try:
        msp = int.from_bytes(bytes(image[vector_base + i] for i in range(4)), "little")
    except KeyError as exc:
        raise ValueError("missing initial stack pointer from application HEX") from exc
    if msp != SRAM_END:
        raise ValueError(f"initial MSP {msp:#x} differs from {DEVICE} SRAM end {SRAM_END:#x}")
    return used, unused, msp


def check_image(lines, flash_start, nv_base):
    base = 0
    ended = False
    image = {}
    for number, line in enumerate(lines, 1):
        if not line.startswith(":") or ended:
            raise ValueError(f"invalid HEX line {number}")
        row = bytes.fromhex(line[1:])
        if len(row) < 5 or len(row) != row[0] + 5 or sum(row) & 255:
            raise ValueError(f"invalid length or checksum at line {number}")
        size, address, kind = row[0], int.from_bytes(row[1:3], "big"), row[3]
        payload = row[4:-1]
        if kind == 0:
            start = base + address
            if start < FLASH_END and start + size > nv_base:
                raise ValueError(f"HEX programs reserved NV at line {number}, address {start:#x}")
            if start < flash_start:
                raise ValueError(f"HEX programs below application region at line {number}, address {start:#x}")
            for offset, value in enumerate(payload, start):
                if offset in image:
                    raise ValueError(f'duplicate HEX address {offset:#x}')
                image[offset] = value
        elif kind in (2, 4) and size == 2 and address == 0:
            base = int.from_bytes(payload, "big") << (4 if kind == 2 else 16)
        elif kind == 1 and size == 0 and address == 0:
            ended = True
        elif kind not in (3, 5) or size != 4:
            raise ValueError(f"unexpected HEX record at line {number}")
    if not ended or not image:
        raise ValueError("missing image data or end record")
    return image


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", choices=["Debug", "Release"], default="Release")
    parser.add_argument("--objcopy", default=shutil.which("tiarmobjcopy"))
    args = parser.parse_args()
    build = ROOT / args.build
    genmap = (build / "syscfg/ti_utils_build_linker.cmd.genmap").read_text()
    oad_dual = bool(re.search(r"^#define ti_utils_build_GenMap_OAD_DUAL_IMAGE 0x1$", genmap, re.M))
    nv_base = OAD_DUAL_IMAGE_BASE if oad_dual else NON_OAD_BASE
    if oad_dual:
        hdr_match = re.search(r"^#define ti_utils_build_GenMap_APP_HDR_ADDR (0x[0-9a-fA-F]+)$", genmap, re.M)
        if not hdr_match:
            raise ValueError("missing APP_HDR_ADDR in genmap for OAD_DUAL_IMAGE")
        app_hdr = int(hdr_match[1], 16)
        flash_start = app_hdr + 0x100
        flash_size = (nv_base - app_hdr) // 2 - 0x100
    else:
        flash_start = 0
        flash_size = nv_base

    layout = (build / f"{NAME}.map").read_text()
    app_region = "APP_SLOT" if oad_dual else "FLASH"
    for name, start, size in ((app_region, flash_start, flash_size), ("NVS_SLOT", nv_base, PAGE * COUNT)):
        row = re.search(rf"^\s*{name}\s+([\da-fA-F]+)\s+([\da-fA-F]+)\s", layout, re.M)
        if row is None or tuple(int(x, 16) for x in row.groups()) != (start, size):
            raise ValueError(f"unexpected {name} region (expected {start:#x}, {size:#x})")
    project = ET.parse(ROOT / ".cproject")
    for config in project.findall(".//cconfiguration"):
        defines = [v.get("value") for v in config.iter("listOptionValue")]
        devices = [d for d in defines if d and d.startswith("DEVICE_CONFIGURATION_ID=")]
        if devices != [f"DEVICE_CONFIGURATION_ID=Cortex M.{DEVICE}"]:
            raise ValueError(f"expected {DEVICE} target in {config.get('id')}")
        if [d for d in defines if d and d.startswith("NVOCMP_NVPAGES=")] != [f"NVOCMP_NVPAGES={COUNT}"]:
            raise ValueError(f"unexpected page count in {config.get('id')}")
    for suffix, expected in (("BASE", nv_base), ("SIZE", PAGE * COUNT)):
        match = re.search(rf"^#define ti_utils_build_GenMap_NVS_CONFIG_NVSINTERNAL_{suffix} (0x[0-9a-fA-F]+)$", genmap, re.M)
        if not match or int(match[1], 16) != expected:
            raise ValueError(f"generated NVS {suffix} mismatch")

    out = build / f"{NAME}.out"
    elf = out.read_bytes()
    if elf[:6] != bytes.fromhex("7f454c460101"):
        raise ValueError("expected little-endian ELF32")
    phoff = struct.unpack_from("<I", elf, 28)[0]
    stride, count = struct.unpack_from("<HH", elf, 42)
    reservations = []
    for index in range(count):
        kind, _, _, addr, filesz, memsz = struct.unpack_from("<6I", elf, phoff + stride * index)
        if kind == 1 and addr < FLASH_END and addr + memsz > nv_base:
            reservations.append((addr, filesz, memsz))
    if reservations != [(nv_base, 0, COUNT * PAGE)]:
        raise ValueError(f"unexpected ELF NV reservation {reservations}")

    flash_h = (ROOT / "5_Storage/bms_flash.h").read_text()
    log_base, log_pages = (int(re.search(rf"^#define BMS_FLASH_LOG_{name}\s+\((0x[0-9a-fA-F]+|\d+)u\)", flash_h, re.M)[1], 0)
                           for name in ("BASE", "PAGES"))
    log_end = log_base + log_pages * PAGE
    if log_base % PAGE or log_base < nv_base + COUNT * PAGE or log_end > KEY_STORE:
        raise ValueError(f"fault-log region {log_base:#x}..{log_end:#x} overlaps NV or the key store")

    installed = check_image((build / f"{NAME}.hex").read_text().splitlines(), flash_start, nv_base)
    used, unused, msp = check_sram(genmap, layout, installed, flash_start)
    kept = re.search(r"^\.TI\.noinit\s+\*?\s*\d+\s+([\da-fA-F]+)\s+([\da-fA-F]+)\s+UNINITIALIZED", layout, re.M)
    if not kept or int(kept[1], 16) != KEPT_RAM or not int(kept[2], 16):
        raise ValueError(f"expected .TI.noinit, not loaded, at {KEPT_RAM:#x}: the bootloader overwrites other places")
    if not args.objcopy:
        makefile = (build / "makefile").read_text()
        root = re.search(r'^CG_TOOL_ROOT\s*[:?]?=\s*"?([^"\r\n]+)', makefile, re.M)
        if root:
            args.objcopy = str(Path(root[1].strip()) / "bin/tiarmobjcopy")
    if not args.objcopy:
        parser.error("supply --objcopy with the TI compiler's tiarmobjcopy executable")
    with tempfile.TemporaryDirectory() as directory:
        regenerated = Path(directory) / "fresh.hex"
        subprocess.run([args.objcopy, "-O", "ihex", str(out), str(regenerated)], check=True)
        if check_image(regenerated.read_text().splitlines(), flash_start, nv_base) != installed:
            raise ValueError("HEX differs from the current OUT")
    print(f"{args.build}: all {len(installed):,} HEX bytes match the linked OUT.")
    print(f"{DEVICE} SRAM: {used:,} bytes used, {unused:,} unallocated, initial MSP {msp:#x}.")
    for index in range(COUNT):
        lo = nv_base + index * PAGE
        print(f"NV page {index}: 0x{lo:05X}..0x{lo+PAGE-1:05X}")
    print(f"Fault log: 0x{log_base:05X}..0x{log_end - 1:05X} ({log_pages} pages, outside NVOCMP and both OAD slots)")
    print(f"Signing key store: 0x{KEY_STORE:05X}..0x{FLASH_END - 1:05X}")
    print("HEX contains no data in Main, either previous NV region or the fault log.")


if __name__ == "__main__":
    main()
