"""Check Main's link reservation and every programmed Intel HEX data record."""
from pathlib import Path
import re
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
BASE = 0x73000
PAGE = 0x800
COUNT = 6
FLASH_END = 0x80000


def check_image(lines):
    base = 0
    ended = False
    data_bytes = 0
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
            if start < FLASH_END and start + size > BASE:
                raise ValueError(f"HEX programs reserved NV at line {number}, address {start:#x}")
            data_bytes += size
        elif kind in (2, 4) and size == 2 and address == 0:
            base = int.from_bytes(payload, "big") << (4 if kind == 2 else 16)
        elif kind == 1 and size == 0 and address == 0:
            ended = True
        elif kind not in (3, 5) or size != 4:
            raise ValueError(f"unexpected HEX record at line {number}")
    if not ended or not data_bytes:
        raise ValueError("missing image data or end record")


def main():
    layout = (ROOT / "Release/basic_ble.map").read_text()
    for name, start, size in (("FLASH", 0, BASE), ("NVS_SLOT", BASE, PAGE * COUNT)):
        row = re.search(rf"^\s*{name}\s+([\da-fA-F]+)\s+([\da-fA-F]+)\s", layout, re.M)
        if row is None or tuple(int(x, 16) for x in row.groups()) != (start, size):
            raise ValueError(f"unexpected {name} region")
    project = ET.parse(ROOT / ".cproject")
    for config in project.findall(".//cconfiguration"):
        defines = [v.get("value") for v in config.iter("listOptionValue")]
        if [d for d in defines if d and d.startswith("NVOCMP_NVPAGES=")] != [f"NVOCMP_NVPAGES={COUNT}"]:
            raise ValueError(f"unexpected page count in {config.get('id')}")
    check_image((ROOT / "Release/basic_ble.hex").read_text().splitlines())
    for index in range(COUNT):
        lo = BASE + index * PAGE
        print(f"NV page {index}: 0x{lo:05X}..0x{lo+PAGE-1:05X}")
    print("HEX contains no data in Main or either previous NV region.")


if __name__ == "__main__":
    main()
