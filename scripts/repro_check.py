#!/usr/bin/env python3
"""Check that two full builds produce byte-identical artifacts (item 0021).

The script builds twice from a clean tree and compares the SHA-256 of every
file under out/. It needs a full toolchain, so it is a separate target
rather than part of the fast gate.
"""

from __future__ import annotations

import hashlib
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out"


def build() -> int:
    result = subprocess.run(
        ["make", "clean"], cwd=str(ROOT), capture_output=True, text=True,
    )
    if result.returncode != 0:
        print(f"make clean failed: {result.stderr[-400:]}")
        return 1
    jobs = str(os.cpu_count() or 4)
    result = subprocess.run(
        ["make", f"-j{jobs}", "all"], cwd=str(ROOT), capture_output=True, text=True,
    )
    if result.returncode != 0:
        print(f"make all failed: {(result.stderr or result.stdout)[-800:]}")
        return 1
    return 0


def digests() -> dict[str, str]:
    result: dict[str, str] = {}
    for path in sorted(p for p in OUT.rglob("*") if p.is_file()):
        digest = hashlib.sha256()
        with path.open("rb") as handle:
            for chunk in iter(lambda: handle.read(1 << 20), b""):
                digest.update(chunk)
        result[str(path.relative_to(ROOT))] = digest.hexdigest()
    return result


def main() -> int:
    print("repro: first build ...", flush=True)
    if build() != 0:
        print("[FAIL] repro: the first build failed")
        return 1
    first = digests()
    print(f"repro: {len(first)} artifacts hashed; second build ...", flush=True)
    if build() != 0:
        print("[FAIL] repro: the second build failed")
        return 1
    second = digests()

    only_first = sorted(set(first) - set(second))
    only_second = sorted(set(second) - set(first))
    changed = sorted(path for path in set(first) & set(second)
                     if first[path] != second[path])
    if only_first or only_second or changed:
        print(f"[FAIL] repro: {len(changed)} artifact(s) differ, "
              f"{len(only_first)} missing, {len(only_second)} extra")
        for path in changed[:10]:
            print(f"  {path}")
        for path in (only_first + only_second)[:10]:
            print(f"  {path} (only in one build)")
        return 1
    print(f"[PASS] repro: {len(first)} artifacts are byte-identical across "
          "two clean builds")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
