#!/usr/bin/env python3
"""Baseline-relative clang-format gate for the tracked C sources.

The tree carries a large amount of pre-existing clang-format debt (the
project predates a shared .clang-format), so a plain `--Werror` gate would
fail on almost every file. The current per-file violation counts are stored
in tools/ci/clang-format-baseline.json; the gate fails only when a file gets
*more* violations or a new unformatted file appears. Refresh the baseline
deliberately with `make check-format-update`.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

from ci_common import ROOT, dump_json, ensure_out, report

BASELINE = ROOT / "tools" / "ci" / "clang-format-baseline.json"
VIOLATION = re.compile(
    r"^(.+?):\d+:\d+: (?:error|warning): code should be clang-formatted"
)


def tracked_sources() -> list[str]:
    result = subprocess.run(
        ["git", "ls-files", "-z", "*.c", "*.h"],
        cwd=str(ROOT), capture_output=True, text=True,
    )
    if result.returncode != 0:
        raise RuntimeError("cannot list tracked C sources")
    skip = {"build", "out", "target"}
    return [
        item for item in result.stdout.split("\0") if item
        and (ROOT / item).is_file()
        and not any(part in skip for part in Path(item).parts)
    ]


def collect() -> dict[str, int]:
    files = tracked_sources()
    if not files:
        return {}
    counts: dict[str, int] = {}
    for i in range(0, len(files), 80):
        result = subprocess.run(
            ["clang-format", "--dry-run", "--Werror", *files[i:i + 80]],
            cwd=str(ROOT), capture_output=True, text=True,
        )
        output = result.stdout + result.stderr
        if "command not found" in output or "No such file or directory" in output:
            raise RuntimeError("clang-format is not installed")
        for line in output.splitlines():
            match = VIOLATION.match(line)
            if match:
                name = match.group(1)
                counts[name] = counts.get(name, 0) + 1
    return counts


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--update-baseline", action="store_true")
    args = parser.parse_args()

    ensure_out()
    out_dir = ROOT / "out" / "ci"
    try:
        current = collect()
    except Exception as exc:
        report(False, "clang-format collection", f"{type(exc).__name__}: {exc}")
        return 1
    dump_json(out_dir / "clang-format-current.json", current)

    if args.update_baseline:
        BASELINE.parent.mkdir(parents=True, exist_ok=True)
        dump_json(BASELINE, current)
        print(f"baseline updated: {BASELINE.relative_to(ROOT)} "
              f"({len(current)} unformatted files, {sum(current.values())} violations)")
        return 0

    if not BASELINE.is_file():
        report(False, "clang-format-baseline",
               f"missing baseline; run make check-format-update")
        return 1

    old = json.loads(BASELINE.read_text(encoding="utf-8"))
    regressions = sorted(
        ((path, count - old.get(path, 0)) for path, count in current.items()
         if count > old.get(path, 0)),
        key=lambda item: (-item[1], item[0]),
    )
    fixed_files = sorted(path for path, count in old.items()
                         if count > current.get(path, 0))
    ok = not regressions
    detail = (f"{len(current)} unformatted files, {sum(current.values())} violations"
              f" ({len(fixed_files)} files improved)")
    report(ok, "clang-format-baseline", detail if ok else "")
    for path, added in regressions[:25]:
        print(f"  NEW violations: {path} (+{added})")
    if len(regressions) > 25:
        print(f"  ... and {len(regressions) - 25} more")
    dump_json(out_dir / "clang-format-regressions.json", {
        "ok": ok,
        "regressions": [{"file": path, "added": n} for path, n in regressions],
        "fixed_files": fixed_files,
    })
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
