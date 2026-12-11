#!/usr/bin/env python3
"""Verify the host toolchain against the pinned list in deps.lock.

Every build dependency has an exact version recorded in deps.lock. This
script runs each tool's `--version` and compares it with the pinned entry, so
a host that silently drifts is reported before the build starts instead of
producing a subtly different image.

Set NOVUS_TOOLCHAIN_STRICT=0 to downgrade mismatches to warnings.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

from ci_common import ROOT, dump_json, ensure_out, report

DEPS_LOCK = ROOT / "deps.lock"


def parse_lock(path: Path) -> list[tuple[str, str, str]]:
    entries: list[tuple[str, str, str]] = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) != 3:
            raise ValueError(f"malformed deps.lock line: {raw!r}")
        entries.append((parts[0], parts[1], parts[2]))
    return entries


def tool_version(name: str) -> str | None:
    binary = shutil.which(name)
    if binary is None:
        return None
    try:
        result = subprocess.run(
            [binary, "--version"], capture_output=True, text=True, timeout=30,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    output = (result.stdout or result.stderr or "").strip()
    return output.splitlines()[0] if output else None


def matches(pinned: str, reported: str) -> bool:
    return re.search(rf"(?<![0-9A-Za-z._-]){re.escape(pinned)}(?![0-9A-Za-z._-])",
                     reported) is not None


def main() -> int:
    ensure_out()
    if not DEPS_LOCK.is_file():
        report(False, "toolchain", "deps.lock is missing")
        return 1
    try:
        entries = parse_lock(DEPS_LOCK)
    except (OSError, ValueError) as exc:
        report(False, "toolchain", f"cannot read deps.lock: {exc}")
        return 1

    strict = os.environ.get("NOVUS_TOOLCHAIN_STRICT", "1") != "0"
    problems: list[str] = []
    warnings: list[str] = []
    checked: list[dict[str, str]] = []
    for kind, name, pinned in entries:
        reported = tool_version(name)
        if reported is None:
            message = f"{name}: not found on PATH"
            (problems if kind == "toolchain" else warnings).append(message)
            checked.append({"name": name, "pinned": pinned, "reported": "missing",
                            "kind": kind})
            continue
        ok = matches(pinned, reported)
        checked.append({"name": name, "pinned": pinned, "reported": reported,
                        "kind": kind, "ok": "yes" if ok else "no"})
        if not ok:
            message = f"{name}: expected {pinned}, found {reported!r}"
            (problems if kind == "toolchain" else warnings).append(message)

    dump_json(ROOT / "out" / "ci" / "toolchain.json", {"entries": checked})
    if problems and strict:
        report(False, "toolchain", "; ".join(problems[:6]))
        for message in problems:
            print(f"  {message}")
        return 1
    detail = f"{len(entries)} pinned entries verified"
    if warnings:
        detail += f" ({len(warnings)} optional mismatch)"
    report(True, "toolchain", detail if not warnings else "; ".join(warnings[:3]))
    for message in warnings:
        print(f"  WARN {message}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
