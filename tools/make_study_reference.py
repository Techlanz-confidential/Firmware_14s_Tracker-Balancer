"""Write the generated chapters of docs/Firmware_Study_Guide from the sources and the last Release build:

    11_GLOBAL_VARIABLE_DICTIONARY.md  every file-level and static variable
    12B_STRUCTURE_LAYOUTS.md          every structure with the offsets the TI compiler uses
    17_FUNCTION_REFERENCE.md          every function, who calls it and in which context

Run it from the project root after a Release build in CCS:  python tools/make_study_reference.py
"""
import argparse
import collections
from pathlib import Path
import re
import subprocess
import tempfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "docs/Firmware_Study_Guide"
NAME = ET.parse(ROOT / ".project").findtext("name")
FOLDERS = ("1_Init", "2_AFE_Layer", "3_BLE", "4_Models/bms", "4_Models/generated", "5_Storage", "6_SOC_Indicator", "7_Recovery")
SKIP = {"osal_icall_ble.c", "bms_flight_log.c", "bms_flight_log.h"}  # TI's file; switched off
KEYWORDS = {"if", "for", "while", "switch", "return", "sizeof", "defined", "do", "else", "case"}
TOKENS = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)

# Where execution starts. Everything a function calls runs in the context of its caller.
ROOTS = {
    "boot": ["main"],
    "core SWI": ["BmsCore_SwiHandler"],
    "interrupt": ["BmsCore_ClockIsr", "BmsCore_AlertEdgeIsr", "BmsCore_ButtonEdgeIsr", "Afe_I2cCallback", "BmsSched_TimerIsr",
                  "vApplicationStackOverflowHook"],
    "BLE task": ["App_StackInitDoneHandler", "BmsSched_DispatchInTask", "App_TaskWatchdogAndRecovery", "App_TaskAfeRecovery",
                 "App_TaskUsageAndClock", "BmsTelemetry_ServiceFaultLog", "BmsTelemetry_ServiceConfig", "App_TaskSocDisplay",
                 "BmsTelemetry_SyncPowerMode", "BmsTelemetry_ServiceBle", "BmsTlm_ReadAttr", "BmsTlm_WriteAttr",
                 "Peripheral_GAPAdvEventHandler", "Peripheral_GAPConnEventHandler", "Connection_ConnEventHandler",
                 "Connection_GattEventHandler", "Connection_HciEventHandler", "Oad_ProfileCallback", "KeyRotReadAttrCB",
                 "KeyRotWriteAttrCB", "criticalErrorHandler", "AssertHandler", "BmsTelemetry_SaveBeforeReset"],
}
CALLBACKS = {  # passed as a pointer, so no call shows in the source
    "BmsCore_SwiHandler": "SwiP, posted by the 10 ms tick, I2C, SW1 and ALERT", "BmsCore_ClockIsr": "ClockP timer",
    "BmsCore_AlertEdgeIsr": "GPIO driver, ALERT edge", "BmsCore_ButtonEdgeIsr": "GPIO driver, SW1 edge",
    "Afe_I2cCallback": "TI I2C driver", "BmsSched_TimerIsr": "ClockP timer", "BmsSched_DispatchInTask": "BLEAppUtil task",
    "BmsCore_OnCellsReady": "BmsAfe_Step (cellsReady)", "BmsCore_WakeSwi": "bq76952_sm.c (afe_wakeFn)",
    "BmsTlm_ReadAttr": "GATT server", "BmsTlm_WriteAttr": "GATT server", "KeyRotReadAttrCB": "GATT server",
    "KeyRotWriteAttrCB": "GATT server", "App_StackInitDoneHandler": "BLEAppUtil, stack ready",
    "criticalErrorHandler": "BLEAppUtil", "AssertHandler": "BLE stack assert", "Oad_ProfileCallback": "TI OAD profile",
    "BmsTelemetry_SaveBeforeReset": "SystemRecovery_Process (beforeReset)", "main": "C runtime after reset",
    "vApplicationStackOverflowHook": "FreeRTOS", "Peripheral_GAPAdvEventHandler": "GAP events",
    "Peripheral_GAPConnEventHandler": "GAP events", "Connection_ConnEventHandler": "GAP events",
    "Connection_GattEventHandler": "GATT events", "Connection_HciEventHandler": "HCI events",
}
PERIODS = {"App_TaskWatchdogAndRecovery": "300 ms", "App_TaskAfeRecovery": "100 ms", "App_TaskUsageAndClock": "1 s",
           "BmsTelemetry_ServiceFaultLog": "300 ms", "BmsTelemetry_ServiceConfig": "100 ms", "App_TaskSocDisplay": "200 ms",
           "BmsTelemetry_SyncPowerMode": "200 ms", "BmsTelemetry_ServiceBle": "100 ms", "BmsCore_SwiHandler": "10 ms and on events"}


def blank(match):
    return re.sub(r"[^\n]", " ", match[0])


def one_line(text):
    text = re.sub(r"\s*\n\s*\*?\s*", " ", text).strip(" */<")
    return re.sub(r"\s+", " ", text).replace("|", "\\|")


def brief(comment):
    if not comment:
        return ""
    text = re.sub(r"^/\*+<?|\*/$", "", comment.strip())
    text = re.sub(r"\n\s*\*\s*\n.*", "", re.sub(r"\n\s*\* ?@(param|return|note|see).*", "", text, flags=re.S), flags=re.S)
    text = one_line(re.sub(r"@brief\s*", "", text))
    return text if len(text) < 330 else text[:326].rsplit(" ", 1)[0] + " ..."


class Source:
    def __init__(self, path):
        self.path, self.rel = path, path.relative_to(ROOT).as_posix()
        self.text = path.read_text(encoding="utf-8").replace("\r\n", "\n")
        self.code = TOKENS.sub(blank, self.text)
        self.functions, self.outside = {}, []
        depth, start = 0, 0
        for m in re.finditer(r"[{};]", self.code):
            if m[0] == "{":
                depth += 1
                if depth == 1:
                    opening = m.start()
            elif m[0] == "}":
                depth -= 1
                if depth == 0:
                    head = re.sub(r"^\s*#[^\n]*$", blank, self.code[start:opening], flags=re.M)
                    f = re.search(r"([A-Za-z_][\w \t\n*]*?[ *\n])([A-Za-z_]\w*)\s*\(([^{}]*)\)\s*$", head, re.S)
                    if f and f[2] not in KEYWORDS and "=" not in head:
                        begin = start + f.start(1) + len(f[1]) - len(f[1].lstrip())
                        self.functions[f[2]] = (begin, opening, m.end(), re.sub(r"\s+", " ", self.code[begin:opening]).strip())
                        start = m.end()
            elif depth == 0:
                self.outside.append((start, m.end()))
                start = m.end()

    def line(self, at):
        return self.text.count("\n", 0, at) + 1

    def comment_before(self, at):
        head = self.text[:at].rstrip(" \t")
        if head.endswith("\n"):
            head = head[:-1]
        return head[head.rindex("/*"):] if head.endswith("*/") else ""

    def body(self, name):
        begin, opening, end, _ = self.functions[name]
        return self.code[opening:end]


def link(rel, line=None):
    return f"[{Path(rel).name}{':' + str(line) if line else ''}](../../{rel.replace(' ', '%20')}{'#L' + str(line) if line else ''})"


def load():
    files = [p for d in FOLDERS for p in sorted((ROOT / d).rglob("*.[ch]")) if p.name not in SKIP and ("generated" not in p.parts or p.suffix == ".c")]
    return [Source(p) for p in files]


def contexts(calls):
    where = collections.defaultdict(set)
    for context, roots in ROOTS.items():
        stack = [r for r in roots if r in calls]
        while stack:
            name = stack.pop()
            if context not in where[name]:
                where[name].add(context)
                stack += calls[name]
    return where


def symbols(nm, elf):
    found = collections.defaultdict(list)
    for row in subprocess.run([nm, "-S", str(elf)], check=True, capture_output=True, text=True).stdout.splitlines():
        m = re.match(r"([\da-f]{8}) ([\da-f]{8}) (\w) (\S+)", row)
        if m:
            found[m[4]].append((int(m[1], 16), int(m[2], 16)))
    return found


def section(address):
    for start, end, name in ((0x20000460, 0x20007000, ".bss"), (0x20007000, 0x20007018, ".TI.noinit"),
                             (0x20007018, 0x20008C00, ".data"), (0x6000, 0x76000, "flash")):
        if start <= address < end:
            return name
    return hex(address)


def variables(sources, nm, elf):
    linked = symbols(nm, elf)
    users = collections.defaultdict(lambda: (set(), set()))
    rows = []
    for s in sources:
        spots = [(a, b, None) for a, b in s.outside]
        for f, (_, opening, end, _) in s.functions.items():
            spots += [(opening + m.start(), opening + m.end(), f)
                      for m in re.finditer(r"\bstatic\b[^;(){]*(?:=[^;]*)?;", s.code[opening:end])]
        for a, b, inside in spots:
            code = re.sub(r"^\s*#[^\n]*$", blank, s.code[a:b], flags=re.M)
            if s.path.suffix == ".h" or re.search(r"\b(typedef|extern|_Static_assert|enum)\b", code) or "GATT_BT_UUID" in code:
                continue
            m = re.match(r"\s*((?:__attribute__\(\(.*?\)\)\s*)?(?:[A-Za-z_]\w*[\s*]+)+)([A-Za-z_]\w*)\s*((?:\[[^\]]*\]\s*)*)(=.*)?;\s*$",
                         code, re.S)
            if not m or m[2] in KEYWORDS:
                continue
            kind = re.sub(r"\s+", " ", re.sub(r"__attribute__\(\(.*?\)\)", "", m[1])).strip()
            if re.search(r"^(static )?(inline |const )*(return|goto|break)", kind):
                continue
            begin = a + m.start(1)
            if any(r[0] is s and r[1] == m[2] and r[3] == inside for r in rows):
                continue  # the other branch of an #if
            tail = re.match(r"[ \t]*(/\*.*?\*/)", s.text[b:b + 700], re.S)
            note = tail[1] if tail else s.comment_before(begin)
            initial = one_line(s.text[a + m.start(4) + 1:b - 1]) if m[4] else "0"
            rows.append((s, m[2], kind + (" " + re.sub(r"\s+", "", m[3]) if m[3] else ""), inside, begin, brief(note),
                         initial if len(initial) < 40 else "table"))
    for s in sources:
        for f in s.functions:
            body = s.body(f)
            for name in {r[1] for r in rows if r[0] is s and (r[3] in (None, f))}:
                if re.search(rf"\b{name}\b", body):
                    written = re.search(rf"\b{name}\b(?:\[[^\]]*\]|\.\w+|->\w+)*\s*(?:[-+*/|&^]|<<|>>)?=(?!=)|(?:\+\+|--)\s*{name}\b|"
                                        rf"\b{name}\b(?:\[[^\]]*\]|\.\w+)*\s*(?:\+\+|--)|(?:memset|memcpy|_construct)\s*\((?:\(void \*\))?&?{name}\b", body)
                    users[(s.rel, name)][0 if written else 1].add(f)
    return rows, users, linked


def write_variables(sources, where, rows, users, linked, build):
    lines = ["# 11. Global variable dictionary", "",
             "Generated by `tools/make_study_reference.py`: do not edit. Every file-level variable and every `static` variable",
             "inside a function of the handwritten modules. Local variables are not here: they live on the stack and end with their function.",
             "", "How to read it:", "",
             "- **Size** is what the TI compiler and linker really used (`tiarmnm` on the linked " + build + " build). `-` means the variable has no",
             "  memory of its own: the optimizer folded it into code, or merged it with neighbours into one block",
             "  (`.L_MergedGlobals`), which is normal with link-time optimization, or this build does not need it.",
             "- **Section**: `.bss` starts at 0, `.data` starts with the initial value from flash, `.TI.noinit` survives a reset, `flash` is constant.",
             "- **Context** is where the functions that use it run. A variable used in the *core SWI* and in the *BLE task* is shared: it is",
             "  a single `volatile` value, or it is accessed with interrupts off, or through the sequence counter `core_seq`.",
             "- A name such as `core_`, `afe_`, `flt_`, `cfg_`, `bmsTlm_` says which file owns the variable. No other file can touch it (`static`).", ""]
    total = 0
    for s in sources:
        mine = [r for r in rows if r[0] is s]
        if not mine:
            continue
        ram = sum(linked[r[1]][0][1] for r in mine if linked.get(r[1]) and linked[r[1]][0][0] >= 0x20000000)
        total += ram
        lines += [f"## {link(s.rel)}", "", f"{len(mine)} variables, {ram} bytes of SRAM with a symbol of their own.", "",
                  "| Variable | Type | Size | Section | Initial | Written by | Read by | Context | Purpose |", "|---|---|---|---|---|---|---|---|---|"]
        for _, name, kind, inside, begin, note, initial in mine:
            placed = linked.get(name) or linked.get(f"{inside}.{name}")
            size, place = (str(placed[0][1]), section(placed[0][0])) if placed else ("-", "-")
            wrote, read = users[(s.rel, name)]
            show = lambda names: ", ".join(f"`{n}`" for n in sorted(names)[:5]) + (f" +{len(names) - 5}" if len(names) > 5 else "") or "-"
            context = ", ".join(sorted({c for f in wrote | read for c in where[f]})) or "-"
            owner = f" (in `{inside}`)" if inside else ""
            lines.append(f"| [`{name}`](../../{s.rel}#L{s.line(begin)}){owner} | `{kind}` | {size} | {place} | `{initial}` | {show(wrote)} | {show(read)} | {context} | {note} |")
        lines.append("")
    lines[4:4] = ["", f"{len(rows)} variables, {total} bytes of SRAM (the merged ones not counted)."]
    (OUT / "11_GLOBAL_VARIABLE_DICTIONARY.md").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return len(rows), total


def write_functions(sources, calls, where, owner):
    called = collections.defaultdict(set)
    for name, targets in calls.items():
        for t in targets:
            called[t].add(name)
    for folder, title in (("8_TI_SDK", "TI OAD service"),):
        for path in (ROOT / folder).rglob("*.c"):
            text = TOKENS.sub(blank, path.read_text(encoding="utf-8", errors="replace"))
            for t in set(re.findall(r"\b([A-Za-z_]\w*)\s*\(", text)) & set(owner):
                CALLBACKS.setdefault(t, f"{title} ({path.name})")
    header_notes = {}
    for s in sources:
        if s.path.suffix == ".h":
            for m in re.finditer(r"^[A-Za-z_][\w \t*]*?\b(\w+)\s*\([^;{}]*\);", s.code, re.M | re.S):
                header_notes.setdefault(m[1], s.comment_before(m.start()))
    lines = ["# 17. Function reference", "",
             "Generated by `tools/make_study_reference.py`: do not edit. One table per source file, in the order of the file.", "",
             "- **Context**: *boot* before FreeRTOS runs, *interrupt*, *core SWI* (highest priority software interrupt), *BLE task*. A function",
             "  with two contexts must work in both.",
             "- **Called by** in *italics* is a callback: the caller got a pointer to the function.",
             "- **Module variables** are the `static` variables of its file that it uses. See [the variable dictionary](11_GLOBAL_VARIABLE_DICTIONARY.md).",
             "- The full comment, with every parameter and the return value, stands above the function: follow the link.", ""]
    count = 0
    for s in sources:
        if not s.functions:
            continue
        lines += [f"## {link(s.rel)}", "", "| Function | Purpose | Called by | Context | Module variables |", "|---|---|---|---|---|"]
        statics = {m[1] for a, b in s.outside for m in [re.search(r"\b(\w+)\s*(?:\[[^\]]*\]\s*)*(?:=|;)", s.code[a:b])] if m and "static" in s.code[a:b]}
        for name, (begin, opening, _, prototype) in s.functions.items():
            count += 1
            note = brief(s.comment_before(begin)) or brief(header_notes.get(name, ""))
            used = sorted(v for v in statics if re.search(rf"\b{v}\b", s.body(name)))
            by = [f"`{c}`" for c in sorted(called[name] - {name})]
            by = ", ".join(by[:5]) + (f" +{len(by) - 5}" if len(by) > 5 else "")
            by = ", ".join(x for x in (by, f"*{CALLBACKS[name]}*" if name in CALLBACKS else "") if x) or "-"
            context = ", ".join(sorted(where[name])) or ("-" if name in CALLBACKS else "only the PC tests")
            context += f", every {PERIODS[name]}" if name in PERIODS else ""
            shown = ", ".join(f"`{v}`" for v in used[:6]) + (f" +{len(used) - 6}" if len(used) > 6 else "")
            lines.append(f"| [`{name}`](../../{s.rel}#L{s.line(begin)})<br>`{prototype.replace('|', chr(92) + '|')}` | {note or '-'} | {by} | {context} | {shown or '-'} |")
        lines.append("")
    lines[2:2] = [f"{count} functions.", ""]
    (OUT / "17_FUNCTION_REFERENCE.md").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return count


def write_layouts(sources, clang, elf):
    """Ask the TI compiler for the layout of every structure of ours (the PC test headers stand in for TI's)."""
    layouts = {}
    fakes = ROOT / "tools/hosttest"
    for s in sources:
        if s.path.suffix != ".c" or "Security" in s.rel or s.path.name in ("app_main.c", "main_freertos.c", "app_oad.c", "app_peripheral.c", "app_connection.c", "app_dev_info.c"):
            continue
        with tempfile.TemporaryDirectory() as tmp:
            text = subprocess.run([clang, "-mcpu=cortex-m0plus", "-c", "-w", "-DFREERTOS", "-DCONFIG_UART2_SOC=0", "-DCONFIG_GPIO_UART2_SOC_TX=20",
                                   "-Xclang", "-fdump-record-layouts", "-I", str(fakes / "ble"), "-I", str(fakes), "-I", str(ROOT), str(s.path),
                                   "-o", str(Path(tmp) / "x.o")], capture_output=True, text=True).stdout
        for block in text.split("*** Dumping AST Record Layout")[1:]:
            head = re.search(r"0 \| (?:struct |union )?(.+)", block)
            size = re.search(r"\[sizeof=(\d+), align=(\d+)\]", block)
            if head and size:
                layouts.setdefault(head[1].strip(), (block, int(size[1]), int(size[2])))
    lines = ["# 12B. Structure layouts", "",
             "Generated by `tools/make_study_reference.py`: do not edit. Offsets, sizes and padding exactly as the TI Arm compiler lays them out for the",
             "Cortex-M0+. Read [chapter 12](12_STRUCTURES_AND_POINTERS.md) first: it explains alignment, padding and who owns what.", ""]
    count = 0
    for s in sources:
        section_lines = []
        for m in re.finditer(r"typedef struct\s*\w*\s*\{(.*?)\n\}\s*(\w+);", s.text, re.S):
            name = m[2]
            found = layouts.get(name) or next((v for k, v in layouts.items() if k.split(" ")[0].endswith(name)), None)
            fields = []
            for row in m[1].split("\n"):
                f = re.match(r"\s*((?:const |volatile |unsigned |struct )*\w+)\s*(\*?\(?\*?\w+\)?[^;/]*);\s*(/\*.*)?", row)
                if f:
                    fields.append((f[1], f[2].strip(), f[3] or ""))
            count += 1
            title = f"### [`{name}`](../../{s.rel}#L{s.line(m.start())})"
            note = brief(s.comment_before(m.start()))
            section_lines += [title, "", (note + " " if note else "") + (f"**{found[1]} bytes, alignment {found[2]}.**" if found else "Size depends on a TI type or this build does not use it."), ""]
            if found:
                offsets, used, previous = [], 0, None
                for o in re.finditer(r"^\s*(\d+) \|   (?! )(.+)$", found[0], re.M):
                    offsets.append((int(o[1]), o[2].strip()))
                section_lines += ["| Offset | Member | Meaning |", "|---|---|---|"]
                notes = {re.match(r"\W*(\w+)", f[1])[1]: brief(f[2]) for f in fields}
                for index, (offset, text) in enumerate(offsets):
                    member = re.search(r"(\w+)$", text)
                    section_lines.append(f"| {offset} | `{text}` | {notes.get(member[1] if member else '', '') or '-'} |")
                section_lines.append("")
        if section_lines:
            lines += [f"## {link(s.rel)}", ""] + section_lines
    (OUT / "12B_STRUCTURE_LAYOUTS.md").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return count, len(layouts)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--elf", type=Path, default=ROOT / "Release" / f"{NAME}.out")
    parser.add_argument("--compiler", type=Path, default=next(iter(sorted(Path("C:/ti").glob("ccs*/ccs/tools/compiler/ti-cgt-armllvm_*/bin"), reverse=True)), None))
    args = parser.parse_args()
    sources = load()
    owner = {f: s for s in sources for f in s.functions}
    calls = {f: {t for t in re.findall(r"\b([A-Za-z_]\w*)\s*\(", s.body(f)) if t in owner} for s in sources for f in s.functions}
    for caller, callee in (("BmsAfe_Step", "BmsCore_OnCellsReady"), ("Afe_NotifyStagedChange", "BmsCore_WakeSwi"), ("main", "appMain")):
        calls[caller].add(callee)
    ROOTS["core SWI"] += ["BmsOcv_Percent"]  # called by the generated SOC models
    where = contexts(calls)
    mode = "current" if re.search(r"^#define BMS_BUILD_MODE BMS_BUILD_CURRENT", (ROOT / "1_Init/bms_build_config.h").read_text(encoding="utf-8"), re.M) else "voltage"
    rows, users, linked = variables(sources, str(args.compiler / "tiarmnm"), args.elf)
    print("variables: %d, %d bytes" % write_variables(sources, where, rows, users, linked, mode))
    print("functions:", write_functions(sources, calls, where, owner))
    print("structures: %d of %d layouts" % write_layouts(sources, str(args.compiler / "tiarmclang"), args.elf))


if __name__ == "__main__":
    main()
