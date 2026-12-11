#!/usr/bin/env python3
"""Check the build artifacts for empty, truncated or damaged files.

Item 0026 asks for artifacts that are not zero-byte, not truncated and not
corrupt. This script walks everything under out/, rejects empty files, and
then parses the container formats the build produces (PE/COFF, ISO 9660,
FAT and NovusFS) far enough to notice a truncated image or a damaged
directory.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out"

sys.path.insert(0, str(Path(__file__).resolve().parent))

from novusimg import FatFS, IsoFS, NovusFS  # noqa: E402

# A flat application blob starts with the _start stub, so it is never empty
# and never a run of zero bytes.
MIN_APP_BLOB = 64


def check_pe(path: Path) -> str | None:
    data = path.read_bytes()
    if len(data) < 0x40:
        return "file is shorter than a DOS header"
    if data[:2] != b"MZ":
        return "missing the MZ signature"
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if e_lfanew + 24 > len(data):
        return "the PE header offset points past the end of the file"
    if data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        return "missing the PE\\0\\0 signature"
    sections = struct.unpack_from("<H", data, e_lfanew + 6)[0]
    opt_size = struct.unpack_from("<H", data, e_lfanew + 20)[0]
    table = e_lfanew + 24 + opt_size
    if table + sections * 40 > len(data):
        return "the section table is truncated"
    end = 0
    for i in range(sections):
        off = table + i * 40
        size = struct.unpack_from("<I", data, off + 16)[0]
        raw = struct.unpack_from("<I", data, off + 20)[0]
        end = max(end, raw + size)
    if end > len(data):
        return f"the last section ends at {end} but the file is {len(data)} bytes"
    return None


def check_iso(path: Path) -> str | None:
    data = path.read_bytes()
    if len(data) % 2048 != 0:
        return "the image length is not a multiple of the 2048-byte sector"
    for lba in range(16, 48):
        descriptor = data[lba * 2048:(lba + 1) * 2048]
        if len(descriptor) < 190 or descriptor[1:6] != b"CD001":
            return "no ISO 9660 volume descriptor found"
        if descriptor[0] == 255:
            break
    return None


def check_fat(path: Path) -> str | None:
    try:
        fat = FatFS(path.read_bytes())
        fat.entries(0)
    except Exception as exc:
        return f"the FAT directory cannot be read: {exc}"
    return None


def check_novusfs(path: Path) -> str | None:
    try:
        fs = NovusFS(path.read_bytes())
        fs.dirents(fs.root)
    except Exception as exc:
        return f"the NovusFS root directory cannot be read: {exc}"
    return None


def main() -> int:
    if not OUT.is_dir():
        print("artifact-check: no out/ directory; run make all first", file=sys.stderr)
        return 1
    # out/ci holds the CI reports, not build artifacts.
    files = sorted(p for p in OUT.rglob("*")
                   if p.is_file() and "ci" not in p.relative_to(OUT).parts)
    if not files:
        print("[FAIL] artifact-check: out/ is empty")
        return 1

    problems: list[str] = []
    for path in files:
        size = path.stat().st_size
        if size == 0:
            problems.append(f"{path.relative_to(ROOT)}: zero-byte file")

    checks = (
        ("NOVUS.EFI", check_pe),
        ("novus-live.iso", check_iso),
        ("novus-testapp.iso", check_iso),
        ("esp.img", check_fat),
        ("esp-desktop.img", check_fat),
        ("esp-shell.img", check_fat),
        ("novus.img", check_novusfs),
    )
    for name, checker in checks:
        path = OUT / name
        if not path.is_file():
            continue
        problem = checker(path)
        if problem:
            problems.append(f"out/{name}: {problem}")

    for path in sorted((OUT / "apps").glob("*.bin")) if (OUT / "apps").is_dir() else []:
        data = path.read_bytes()
        if len(data) < MIN_APP_BLOB:
            problems.append(f"out/apps/{path.name}: truncated application blob "
                            f"({len(data)} bytes)")
        elif not any(data[:MIN_APP_BLOB]):
            problems.append(f"out/apps/{path.name}: the entry stub is all zeros")

    if problems:
        print(f"[FAIL] artifact-check: {len(problems)} problem(s) in "
              f"{len(files)} artifact(s)")
        for item in problems[:20]:
            print(f"  {item}")
        return 1
    print(f"[PASS] artifact-check: {len(files)} artifact(s), none empty, "
          "truncated or damaged")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
