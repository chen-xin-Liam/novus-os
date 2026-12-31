#!/usr/bin/env python3
"""Inventory declared external sources and locked crates for a local candidate."""

from __future__ import annotations

import json
import subprocess
import tomllib
from pathlib import Path

from release_checksums import digest


# Keep the scope and origin in sync with third_party/README.md. A content
# digest identifies a vendored snapshot even when no upstream version was
# recorded. Never synthesize an upstream version or license determination.
VENDORED = (
    ("Nuomi", "https://github.com/Ryan-cpu-lang/Nuomi", "GPL-2.0",
     "host reference", ("third_party/nuomi_pl/",)),
    ("Noto Sans SC subset", "Noto Sans SC", "OFL-1.1",
     "font source", ("third_party/fonts/NotoSansSC-subset.ttf",)),
    ("Unifont bitmap data", "GNU Unifont", "GPLv2 with font embedding exception",
     "embedded data", ("graphics/nd_font_data.bin", "graphics/nd_font_uni.c",
                       "graphics/nd_font_uni.h", "apps/src/unicode_data.rs")),
)


def inventory(root: Path, version: str, commit: str) -> dict:
    raw = subprocess.check_output(["git", "ls-files", "-z"], cwd=root)
    paths = sorted(p.decode("utf-8") for p in raw.split(b"\0") if p)
    external = {p for p in paths if p.startswith("third_party/")}
    external.discard("third_party/README.md")
    components = []
    for name, origin, license_text, scope, entries in VENDORED:
        files = []
        for entry in entries:
            matches = [p for p in paths if p.startswith(entry)] if entry.endswith("/") else [entry]
            if not matches:
                raise ValueError(f"missing source for {name}: {entry}")
            for path in matches:
                file = root / path
                if file.is_symlink() or not file.is_file():
                    raise ValueError(f"expected regular source file: {path}")
                files.append({"path": path, "sha256": digest(file, allow_empty=True)})
                external.discard(path)
        components.append({"name": name, "origin": origin, "declared_license": license_text,
                           "scope": scope, "upstream_version": None, "files": files})
    if external:
        raise ValueError(f"unregistered third-party source: {min(external)}")

    crates = {}
    for path in paths:
        if Path(path).name != "Cargo.lock":
            continue
        with (root / path).open("rb") as handle:
            lock = tomllib.load(handle)
        for pkg in lock["package"]:
            if "source" not in pkg:
                continue
            key = (pkg["name"], pkg["version"], pkg["source"])
            record = crates.setdefault(key, {
                "name": pkg["name"], "version": pkg["version"], "source": pkg["source"],
                "checksum": pkg.get("checksum"), "lockfiles": [],
            })
            if record["checksum"] != pkg.get("checksum"):
                raise ValueError(f"inconsistent lockfile checksum for {key[0]}")
            record["lockfiles"].append(path)

    return {
        "name": "Novus OS", "version": version, "revision": commit,
        "scope": "Declared third-party sources and external Cargo.lock entries. "
                 "Not an audit of binary contents or redistribution rights.",
        "declarations": "third_party/README.md",
        "vendored": components, "external_crates": [crates[k] for k in sorted(crates)],
        "system_components": "components.json", "toolchain": "deps.lock",
    }


def write_inventory(root: Path, bundle: Path, version: str, commit: str) -> None:
    content = inventory(root, version, commit)
    (bundle / "SBOM.json").write_text(
        json.dumps(content, indent=2, ensure_ascii=False) + "\n", encoding="utf-8", newline="\n"
    )
