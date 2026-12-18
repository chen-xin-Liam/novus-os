#!/usr/bin/env python3
"""Verify the published hardware matrix against its kernel table and wire ABI."""
from __future__ import annotations

import re
from pathlib import Path

from ci_common import ROOT, report

FAILURES = 0


def check(name: str, ok: bool, detail: str) -> None:
    global FAILURES
    report(ok, name, detail)
    if not ok:
        FAILURES += 1

items = []
for line in (ROOT / "kernel/hwcap.c").read_text(encoding="utf-8").splitlines():
    m = re.match(r'\s*\{(\d+)u, (\d+)u, (\d+)u, "([^"]+)", "([^"]+)"\},', line)
    if m:
        items.append((int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4), m.group(5)))

check("hwcap-table-count", len(items) == 153, f"{len(items)} kernel entries")
check("hwcap-unique-ids", len({i[0] for i in items}) == len(items),
      f"{len({i[0] for i in items})} unique ids")
check("hwcap-groups", all(1 <= i[1] <= 10 for i in items), "groups 1..10")
check("hwcap-statuses", all(0 <= i[2] <= 4 for i in items), "statuses 0..4")

doc = ROOT / "docs/硬件适配矩阵.md"
check("hwcap-doc-present", doc.is_file(), str(doc.relative_to(ROOT)))
rows = []
if doc.is_file():
    for line in doc.read_text(encoding="utf-8").splitlines():
        m = re.match(r"\|\s*(\d+)\s*\|", line)
        if m:
            rows.append(int(m.group(1)))
check("hwcap-doc-count", len(rows) == 153, f"{len(rows)} documented entries")
check("hwcap-doc-ids", rows == [i[0] for i in items], "document order matches kernel table")

svc_h = (ROOT / "kernel/svc.h").read_text(encoding="utf-8")
svc_c = (ROOT / "kernel/svc.c").read_text(encoding="utf-8")
check("hwcap-service-number", "#define SYS_HWCAP            82u" in svc_h, "SYS_HWCAP=82")
check("hwcap-service-cap", "HWCAP_SNAPSHOT_CAP 24576u" in svc_h, "cap=24576")
check("hwcap-service-registry", '[SYS_HWCAP] = {SYS_HWCAP, "hwcap", UID_CAP_DIAG, 0u, SVC_A_OUT, HWCAP_SNAPSHOT_CAP}' in svc_c,
      "diagnostic service row")
check("hwcap-no-pointer-output", "0x" not in "".join(i[4] for i in items),
      "no addresses in capability notes")

report(FAILURES == 0, "check-hw-matrix", "hardware matrix consistency")
raise SystemExit(1 if FAILURES else 0)
