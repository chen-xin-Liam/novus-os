#!/usr/bin/env python3
"""Derive every version-bearing artifact from the root VERSION file.

Modes:
  python3 scripts/gen_version.py              regenerate kernel/version.h
  python3 scripts/gen_version.py --check      verify the generated header
  python3 scripts/gen_version.py --print KEY  print one VERSION value (Make)
  python3 scripts/gen_version.py --release DIR
      write DIR/os-release (deterministic) and DIR/RELEASE (build metadata)
"""

from __future__ import annotations

import argparse
import datetime
import platform
import re
import socket
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VERSION_FILE = ROOT / "VERSION"
HEADER_FILE = ROOT / "kernel" / "version.h"


def read_version() -> dict[str, str]:
    """Parse the KEY=VALUE VERSION file; fail loudly on a broken source."""
    values: dict[str, str] = {}
    for lineno, raw in enumerate(
        VERSION_FILE.read_text(encoding="utf-8").splitlines(), 1
    ):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise SystemExit(f"VERSION:{lineno}: expected KEY=VALUE")
        key, value = line.split("=", 1)
        values[key.strip()] = value.strip().strip('"')
    for key in ("NOVUS_VERSION", "NOVUS_VERSION_NAME"):
        if not values.get(key):
            raise SystemExit(f"VERSION: missing {key}")
    if not re.fullmatch(r"\d+\.\d+\.\d+", values["NOVUS_VERSION"]):
        raise SystemExit("VERSION: NOVUS_VERSION must be MAJOR.MINOR.PATCH")
    return values


def kernel_version(value: str) -> str:
    """Encode MAJOR.MINOR as the 64-bit constant NKM module headers use.

    Major goes in the high 32 bits and minor in the low 32 bits, so 1.0 is
    0x0000000100000000. A pre-release version such as 0.0.1 would encode to
    0, which is not a usable floor: a module built with `min_kernel_ver = 1`
    (i.e. 0.1) is then newer than the kernel running it and gets refused, so
    every module load fails on a 0.0.x build. The floor is therefore clamped
    to at least 0.1, which is the oldest kernel those module headers target
    (and what tools/nkmgen writes).
    """
    major, minor, _patch = (int(part) for part in value.split("."))
    if major == 0 and minor == 0:
        minor = 1
    return f"0x{major:08x}{minor:08x}ULL"


def header_text(v: dict[str, str]) -> str:
    version = v["NOVUS_VERSION"]
    name = v["NOVUS_VERSION_NAME"]
    return (
        "/* Generated from VERSION by scripts/gen_version.py - do not edit. */\n"
        "#ifndef NOVUS_VERSION_H\n"
        "#define NOVUS_VERSION_H\n\n"
        "#define NOVUS_VERSION_STRING \"" + version + "\"\n"
        "#define NOVUS_VERSION_WSTRING L\"" + version + "\"\n"
        "#define NOVUS_VERSION_NAME \"" + name + "\"\n"
        "#define NOVUS_VERSION_NAME_WSTRING L\"" + name + "\"\n"
        f"#define NOVUS_KERNEL_VERSION {kernel_version(version)}\n\n"
        "#endif /* NOVUS_VERSION_H */\n"
    )


def os_release_text(v: dict[str, str]) -> str:
    version = v["NOVUS_VERSION"]
    name = v["NOVUS_VERSION_NAME"]
    return (
        'NAME="Novus OS"\n'
        f'VERSION="{version} ({name})"\n'
        "ID=novus\n"
        f"VERSION_ID={version}\n"
        f'PRETTY_NAME="Novus OS {version} ({name})"\n'
        "BUILD_ID=novus\n"
    )


def git_value(args: list[str]) -> str:
    try:
        result = subprocess.run(
            ["git", *args],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=10,
        )
        if result.returncode == 0:
            return result.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        pass
    return "unknown"


def release_text(v: dict[str, str]) -> str:
    now = datetime.datetime.now(datetime.timezone.utc)
    tag = git_value(["describe", "--tags", "--exact-match", "HEAD"])
    return (
        f"NOVUS_VERSION={v['NOVUS_VERSION']}\n"
        f"NOVUS_VERSION_NAME={v['NOVUS_VERSION_NAME']}\n"
        f"BUILD_TIMESTAMP={now.strftime('%Y-%m-%dT%H:%M:%SZ')}\n"
        f"BUILD_EPOCH={int(now.timestamp())}\n"
        f"BUILD_HOST={socket.gethostname()}\n"
        f"BUILD_HOST_OS={platform.platform()}\n"
        f"BUILD_GIT_COMMIT={git_value(['rev-parse', 'HEAD'])}\n"
        f"BUILD_GIT_TAG={tag if tag else 'none'}\n"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--check", action="store_true")
    group.add_argument("--print", dest="key", metavar="KEY")
    group.add_argument("--release", metavar="DIR")
    args = parser.parse_args()

    v = read_version()

    if args.key:
        if args.key not in v:
            raise SystemExit(f"VERSION: unknown key {args.key}")
        print(v[args.key])
        return 0

    if args.release:
        out = Path(args.release)
        out.mkdir(parents=True, exist_ok=True)
        (out / "os-release").write_text(os_release_text(v), encoding="utf-8")
        (out / "RELEASE").write_text(release_text(v), encoding="utf-8")
        print(f"wrote {out / 'os-release'} and {out / 'RELEASE'}")
        return 0

    expected = header_text(v)
    if args.check:
        actual = (
            HEADER_FILE.read_text(encoding="utf-8")
            if HEADER_FILE.exists()
            else ""
        )
        if actual != expected:
            print(
                "stale: kernel/version.h does not match VERSION; "
                "run python3 scripts/gen_version.py"
            )
            return 1
        print(f"version {v['NOVUS_VERSION']}: generated files in sync")
        return 0

    HEADER_FILE.write_text(expected, encoding="utf-8")
    print(f"wrote kernel/version.h for Novus OS {v['NOVUS_VERSION']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
