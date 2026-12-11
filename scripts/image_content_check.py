#!/usr/bin/env python3
"""Check that the built images carry no build leftovers (item 0025).

A release image must contain only what the system needs at runtime. This
script walks every image the build produces (the NovusFS volume, the FAT ESP
and the hybrid ISO), lists every file inside it, and rejects anything that
belongs to the build tree rather than to the operating system: object files,
dependency files, caches, test fixtures and host-side development scripts.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from novusimg import FatFS, IsoFS, NovusFS  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out"

# A path that matches any of these must not exist inside a release image.
FORBIDDEN = (
    (re.compile(r"\.o$"), "object file"),
    (re.compile(r"\.d$"), "dependency file"),
    (re.compile(r"\.a$"), "static library"),
    (re.compile(r"(^|/)__pycache__(/|$)"), "python cache"),
    (re.compile(r"(^|/)\.cache(/|$)"), "build cache"),
    (re.compile(r"(^|/)\.git(/|$)"), "git directory"),
    (re.compile(r"-selftest"), "test fixture"),
    (re.compile(r"(^|/)testapp(/|$)"), "test image payload"),
    (re.compile(r"(^|/)scripts(/|$)"), "host-side scripts"),
    (re.compile(r"(^|/)tools(/|$)"), "host-side tools"),
    (re.compile(r"(^|/)(Nuomi_pl|cppcc|win32compat)(/|$)"), "host-side sources"),
    (re.compile(r"\.pdb$|\.ilk$|\.exp$|\.lib$"), "host build artifact"),
)


def novusfs_files(path: Path) -> list[str]:
    fs = NovusFS(path.read_bytes())
    found: list[str] = []
    stack = ["/"]
    while stack:
        current = stack.pop()
        ino = fs.lookup(current) or fs.root
        for _, name in fs.dirents(ino):
            if name in (".", ".."):
                continue
            full = f"{current.rstrip('/')}/{name}"
            if fs.is_dir(full):
                stack.append(full)
            else:
                found.append(full)
    return found


def fat_files(path: Path) -> list[str]:
    fat = FatFS(path.read_bytes())
    found: list[str] = []
    # The root directory lives in cluster 0; lookup() only resolves children.
    stack: list[tuple[str, int | None]] = [("/", None)]
    while stack:
        current, cluster = stack.pop()
        if cluster is None:
            entries = fat.entries(0)
        else:
            entries = fat.entries(cluster)
        for raw, _first, _size, is_dir in entries:
            name = raw.decode("ascii", "replace").rstrip()
            if name in (".", ".."):
                continue
            full = f"{current.rstrip('/')}/{name}"
            if is_dir:
                located = fat.lookup(full)
                if located is not None:
                    stack.append((full, located[0]))
            else:
                found.append(full)
    return found


def iso_files(path: Path) -> list[str]:
    iso = IsoFS(path.read_bytes())
    found: list[str] = []
    # The volume root is the Joliet directory when present, else the primary.
    root_extent, root_size = iso.trees.get("joliet", iso.trees["primary"])
    stack: list[tuple[str, int, int]] = [("/", root_extent, root_size)]
    seen: set[str] = set()
    while stack:
        current, extent, length = stack.pop()
        if current in seen:
            continue
        seen.add(current)
        for name, child_extent, child_length, is_dir in iso.entries(extent, length):
            if name in (".", ".."):
                continue
            full = f"{current.rstrip('/')}/{name}"
            if is_dir:
                stack.append((full, child_extent, child_length))
            else:
                found.append(full)
    return found


def main() -> int:
    if not OUT.is_dir():
        print("image-content: no out/ directory; run make all first", file=sys.stderr)
        return 1
    images: list[tuple[str, list[str]]] = []
    for name, reader in (
        ("novus.img", novusfs_files),
        ("novus-disk.img", novusfs_files),
        ("esp.img", fat_files),
        ("novus-live.iso", iso_files),
    ):
        path = OUT / name
        if not path.is_file():
            continue
        try:
            images.append((name, reader(path)))
        except Exception as exc:  # a malformed image is a failure, not a skip
            print(f"[FAIL] {name}: cannot read image: {exc}")
            return 1

    if not images:
        print("[FAIL] image-content: no image in out/ - build one with "
              "make disk-img iso (or make pipeline)")
        return 1

    problems: list[str] = []
    for name, files in images:
        for entry in files:
            for pattern, label in FORBIDDEN:
                if pattern.search(entry):
                    problems.append(f"{name}: {label}: {entry}")
                    break
    if problems:
        print(f"[FAIL] image-content: {len(problems)} forbidden entries")
        for item in problems[:20]:
            print(f"  {item}")
        return 1
    total = sum(len(files) for _, files in images)
    print(f"[PASS] image-content: {len(images)} image(s), {total} file(s), "
          "no build leftovers")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
