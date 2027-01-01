#!/usr/bin/env python3
"""Validate that a Novus OS image is an AArch64 PE32+ EFI application or ELF.

Usage: check_arm64_image.py <image> [--machine 0xAA64] [--subsystem 10]
       check_arm64_image.py --elf <image>

The ARM64 port builds with clang's aarch64-pc-windows-msvc target and
lld-link, plus an ELF with the assembled exception vector table. The CI gate
inspects the produced files instead of trusting the toolchain: PE signature,
machine type, PE32+ optional header and EFI application subsystem; or ELF64
machine, entry and the 2048-byte aligned 8192-byte .vectors section.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

EFI_SUBSYSTEM = 10
MACHINE_ARM64 = 0xAA64
PE32_PLUS_MAGIC = 0x20B
EM_AARCH64 = 183
VECTOR_ALIGN = 2048
VECTOR_SIZE = 8192


def fail(message: str) -> "int":
    print(f"[FAIL] arm64-image: {message}", file=sys.stderr)
    return 1


def check(path: Path, machine: int, subsystem: int,
          contains: list[str] | None = None) -> "int":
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
    for needle in contains or []:
        if needle.encode("utf-8") not in data:
            return fail(f"image does not contain marker {needle!r}")
    print(
        f"[PASS] arm64-image: {path} is PE32+ machine 0x{machine:04X} "
        f"subsystem {subsystem} entry 0x{entry:08X}"
        + (f" markers {len(contains)}" if contains else "")
    )
    return 0


def check_elf(path: Path) -> "int":
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return fail("missing ELF signature")
    if data[4] != 2 or data[5] != 1:
        return fail("expected ELF64 little-endian")
    machine = struct.unpack_from("<H", data, 18)[0]
    if machine != EM_AARCH64:
        return fail(f"ELF e_machine is {machine}, expected EM_AARCH64 ({EM_AARCH64})")
    entry = struct.unpack_from("<Q", data, 24)[0]
    if entry == 0:
        return fail("ELF entry point is zero")
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize = struct.unpack_from("<H", data, 58)[0]
    e_shnum = struct.unpack_from("<H", data, 60)[0]
    e_shstrndx = struct.unpack_from("<H", data, 62)[0]
    if e_shoff == 0 or e_shentsize < 64 or e_shnum <= e_shstrndx:
        return fail("missing ELF section headers")
    shstr_off = struct.unpack_from("<Q", data, e_shoff + e_shstrndx * e_shentsize + 24)[0]
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        name_off = struct.unpack_from("<I", data, off)[0]
        end = data.find(b"\0", shstr_off + name_off)
        if end < 0 or data[shstr_off + name_off : end] != b".vectors":
            continue
        addr = struct.unpack_from("<Q", data, off + 16)[0]
        size = struct.unpack_from("<Q", data, off + 32)[0]
        align = struct.unpack_from("<Q", data, off + 48)[0]
        if addr % VECTOR_ALIGN != 0 or align < VECTOR_ALIGN:
            return fail(f".vectors is not {VECTOR_ALIGN}-byte aligned")
        if size != VECTOR_SIZE:
            return fail(f".vectors is {size} bytes, expected {VECTOR_SIZE}")
        print(
            f"[PASS] arm64-elf: {path} is ELF64 AArch64 entry 0x{entry:08X} "
            f"with .vectors at 0x{addr:08X} ({size} bytes, align {align})"
        )
        return 0
    return fail("missing .vectors section")


def main() -> "int":
    parser = argparse.ArgumentParser()
    parser.add_argument("image")
    parser.add_argument("--elf", action="store_true", help="validate ELF + .vectors")
    parser.add_argument("--machine", type=lambda v: int(v, 0), default=MACHINE_ARM64)
    parser.add_argument("--subsystem", type=int, default=EFI_SUBSYSTEM)
    parser.add_argument("--contains", action="append", default=[],
                        help="require this ASCII/UTF-8 marker inside the image")
    args = parser.parse_args()
    path = Path(args.image)
    if not path.is_file():
        return fail(f"{path} does not exist")
    return check_elf(path) if args.elf else check(
        path, args.machine, args.subsystem, args.contains
    )


if __name__ == "__main__":
    raise SystemExit(main())
