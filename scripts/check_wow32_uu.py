#!/usr/bin/env python3
"""Check that the WOW32 import table covers the official UU Remote setup.

The fixture scripts/wow32-uu-imports.txt is the exact import list of
UURemote_Setup_4.52.1.7989.exe (NetEase, NSIS Unicode x86, 100836160 bytes,
SHA256 28D5FD650E67D5AD88C68553A799CCB947B563183BDD3370364183601242BF00).

Why this is a gate: PE32 import binding writes one stdcall thunk per import
using the nargs recorded in kernel/wow32.c. An import missing from that table
falls back to the zero-argument generic stub, so calling it leaves the real
arguments on the stack and corrupts the caller. A row with the wrong count
does the same. This checker verifies every name (and the COMCTL32 ordinal) is
present, the table has no duplicate rows, and the thunk region mapped by
kernel/pe32.c is large enough for the whole table.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parent.parent
WOW = (ROOT / "kernel" / "wow32.c").read_text(encoding="utf-8")
HDR = (ROOT / "kernel" / "wow32.h").read_text(encoding="utf-8")
PE32 = (ROOT / "kernel" / "pe32.c").read_text(encoding="utf-8")
FIXTURE = ROOT / "scripts" / "wow32-uu-imports.txt"

def fail(msg: str) -> None:
    print("FAIL:", msg)
    sys.exit(1)

m = re.search(r"#define\s+WOW32_MAX_APIS\s+(\d+)u", HDR)
if not m:
    fail("WOW32_MAX_APIS not found")
max_apis = int(m.group(1))

body = WOW.split("static const wow_api_t g_api[] = {", 1)
if len(body) != 2:
    fail("g_api table not found")
table = body[1].split("\n};", 1)[0]
rows = {}
stub_index = None
for line in table.splitlines():
    m = re.match(r'\s*\{"([^"]+)",\s*"([^"]+)",\s*(\d+),\s*(\d+)\},', line)
    if not m:
        continue
    dll, fn, nargs, direct = m.group(1).lower(), m.group(2), int(m.group(3)), int(m.group(4))
    key = (dll, fn)
    if key in rows:
        fail(f"duplicate WOW32 row {key}")
    if nargs > 12:
        fail(f"{dll}!{fn} nargs {nargs} exceeds argument slots")
    if fn == "NovusImportStub":
        stub_index = len(rows)
    rows[key] = (nargs, direct)

if len(rows) > max_apis:
    fail(f"{len(rows)} WOW32 rows exceed WOW32_MAX_APIS={max_apis}")

# Direct-handler enum indices are hard-coded positions in the original prefix;
# the stub must stay at index 182 or wow32_stub_api() would point elsewhere.
if stub_index != 182:
    fail(f"NovusImportStub is at row {stub_index}, expected 182")
if not re.search(r"WOW_IMPORT_STUB\s*=\s*182\b", WOW):
    fail("WOW_IMPORT_STUB enum is not 182")

# Ordinal imports used by the installer.
ord_map = {}
for m in re.finditer(
    r'dll_is\(dll,\s*"([^"]+)"\)\s*&&\s*ordinal\s*==\s*(\d+)u\)\s*\{\s*'
    r'(?:/\*.*?\*/\s*)?fn\s*=\s*"([^"]+)"',
    WOW,
    re.S,
):
    ord_map[(m.group(1).lower(), int(m.group(2)))] = m.group(3)

want_pages = (max_apis * 16 + 4095) // 4096
if f"(WOW32_MAX_APIS * WOW32_THUNK_LEN + 4095u) / 4096u" not in PE32:
    fail("pe32.c does not size the WOW32 thunk mapping from WOW32_MAX_APIS")
if f"WOW32_THUNK_LEN" not in PE32:
    fail("thunk mapping missing")
if want_pages > 1:
    # thunk area begins at 0x60010000 and TEB at 0x60020000: only 64 KiB room
    if max_apis * 16 > 0x10000:
        fail("thunk table would collide with the WOW32 TEB")

entries = []
for raw in FIXTURE.read_text(encoding="utf-8").splitlines():
    line = raw.strip()
    if not line or line.startswith("#"):
        continue
    dll, name = line.split("!", 1)
    if name.startswith("#"):
        ordinal = int(name[1:])
        target = ord_map.get((dll.lower(), ordinal))
        if target is None:
            fail(f"ordinal {dll}!#{ordinal} has no wow32_ordinal_lookup mapping")
        name = target
    if (dll.lower(), name) not in rows:
        fail(f"missing WOW32 row for {dll}!{name}")
    entries.append((dll.lower(), name))

print(f"PASS: {len(entries)} UU Remote setup imports covered; "
      f"{len(rows)}/{max_apis} WOW32 rows; thunk pages={want_pages}; "
      f"ordinals={len(ord_map)}")
