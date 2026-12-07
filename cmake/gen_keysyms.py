#!/usr/bin/env python3
import re
import sys
from pathlib import Path

header_path = Path(sys.argv[1])
output_path = Path(sys.argv[2])

pattern = re.compile(r"^#define\s+XKB_KEY_([A-Za-z0-9_]+)\s+0x([0-9a-fA-F]+)")

def categorize(name: str, sym: int) -> str:
    if len(name) == 1 and name.isascii() and (name.islower() or name.isdigit()):
        return "Letters & Digits"
    if re.fullmatch(r"F\d+", name):
        return "Function Keys"
    if name.startswith("XF86"):
        return "Media & System (XF86)"
    if name.startswith("KP_"):
        return "Keypad"
    if name in {
        "Shift_L", "Shift_R", "Control_L", "Control_R", "Alt_L", "Alt_R",
        "Super_L", "Super_R", "Meta_L", "Meta_R", "Hyper_L", "Hyper_R",
        "Caps_Lock", "Num_Lock", "Scroll_Lock", "ISO_Level3_Shift", "Mode_switch",
    }:
        return "Modifiers"
    if name in {
        "Return", "Escape", "BackSpace", "Tab", "ISO_Left_Tab", "space",
        "Delete", "Insert", "Home", "End", "Prior", "Next", "Page_Up", "Page_Down",
        "Left", "Right", "Up", "Down", "Print", "Sys_Req", "Pause", "Break", "Menu",
    }:
        return "Navigation & System"
    if 0x0020 <= sym <= 0x007E:
        return "Punctuation & Symbols"
    return "Other XKB Keysyms"

seen_names = set()
entries = []

for line in header_path.read_text(encoding="utf-8", errors="ignore").splitlines():
    m = pattern.match(line)
    if not m:
        continue
    name, hex_val = m.group(1), m.group(2)
    sym = int(hex_val, 16)
    if name in {"NoSymbol", "VoidSymbol"}:
        continue
    # Bindings normalize A-Z to unmodified base lowercase a-z.
    if 0x0041 <= sym <= 0x005A and len(name) == 1:
        continue
    if name in seen_names:
        continue
    seen_names.add(name)
    entries.append((categorize(name, sym), name, sym))

category_order = {
    "Letters & Digits": 0,
    "Navigation & System": 1,
    "Function Keys": 2,
    "Media & System (XF86)": 3,
    "Punctuation & Symbols": 4,
    "Keypad": 5,
    "Modifiers": 6,
    "Other XKB Keysyms": 7,
}
entries.sort(key=lambda item: (category_order[item[0]], item[1].lower(), item[1]))

output_path.parent.mkdir(parents=True, exist_ok=True)
lines = [
    "// Auto-generated from xkbcommon-keysyms.h; do not edit manually.",
    "constexpr KeysymInfo generated_keysyms[] = {",
]
for category, name, sym in entries:
    lines.append(f'    {{"{name}", 0x{sym:08x}u, "{category}"}},')
lines.append("};")
output_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
