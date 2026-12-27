#!/usr/bin/env python3
"""Validate that a Novus OS image is a PE32+ EFI application for a given
machine type.

Usage: check_arm64_image.py <image> [--machine 0xAA64] [--subsystem 10]

The ARM64 port builds with clang's aarch64-pc-windows-msvc target and
lld-link, so the CI gate checks the produced file instead of trusting the
toolchain: PE signature, machine type, PE32+ optional header and the EFI
application subsystem.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

EFI_SUBSYSTEM = 10
MACHINE_ARM64 = 0xAA64
PE32_PLUS_MAGIC = 0x20B


def fail(message: str) -> "int":
    print(f"[FAIL] arm64-image: {message}", file=sys.stderr)
    return 1


def check(path: Path, machine: int, subsystem: int) -> "int":
    data = path.read_bytes()
    if len(data) < 0x40:
        return fail("file is too small to be a PE image")
    if data[:2] != b"MZ":
        return fail("missing MZ signature")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 > len(data) or data[pe_off : pe_off + 4] != b"PE\0\0":
        return fail("missing PE signature")
    machine_id = struct.unpack_from("<H", data, pe_off + 4)[0]
    if machine_id != machine:
        return fail(f"machine type is 0x{machine_id:04X}, expected 0x{machine:04X}")
    subsystem_id = struct.unpack_from("<H", data, pe_off + 0x5C)[0]
    if subsystem_id != subsystem:
        return fail(f"subsystem is {subsystem_id}, expected {subsystem}")
    magic = struct.unpack_from("<H", data, pe_off + 24)[0]
    if magic != PE32_PLUS_MAGIC:
        return fail(f"optional header magic is 0x{magic:03X}, expected PE32+")
    entry = struct.unpack_from("<I", data, pe_off + 24 + 16)[0]
    if entry == 0:
        return fail("entry point is zero")
    print(
        f"[PASS] arm64-image: {path} is PE32+ machine 0x{machine:04X} "
        f"subsystem {subsystem} entry 0x{entry:08X}"
    )
    return 0


def main() -> "int":
    parser = argparse.ArgumentParser()
    parser.add_argument("image")
    parser.add_argument("--machine", type=lambda v: int(v, 0), default=MACHINE_ARM64)
    parser.add_argument("--subsystem", type=int, default=EFI_SUBSYSTEM)
    args = parser.parse_args()
    path = Path(args.image)
    if not path.is_file():
        return fail(f"{path} does not exist")
    return check(path, args.machine, args.subsystem)


if __name__ == "__main__":
    raise SystemExit(main())
