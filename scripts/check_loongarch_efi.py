#!/usr/bin/env python3
"""Validate a Novus OS LoongArch PE32+ EFI application.

Usage: check_loongarch_efi.py <image>

UEFI refuses to load a PE image that claims RELOCS_STRIPPED while having no
base relocations, so this checks the things a loader actually looks at:
DOS/PE signatures, machine type, PE32+ optional header, EFI application
subsystem, a non-zero entry RVA, SectionAddress/SectionAlignment agreement,
SizeOfImage covering every section, the .reloc data directory and a valid
base-relocation block inside it.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

MACHINE_LOONGARCH64 = 0x6264
EFI_SUBSYSTEM = 10
PE32_PLUS_MAGIC = 0x20B
IMAGE_FILE_RELOCS_STRIPPED = 0x0001
RELOC_ABSOLUTE = 0


def fail(message: str) -> "int":
    print(f"[FAIL] loongarch-efi: {message}", file=sys.stderr)
    return 1


def check(path: Path) -> "int":
    data = path.read_bytes()
    if len(data) < 0x40 or data[:2] != b"MZ":
        return fail("missing MZ signature")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if pe + 24 > len(data) or data[pe : pe + 4] != b"PE\0\0":
        return fail("missing PE signature")
    machine = struct.unpack_from("<H", data, pe + 4)[0]
    if machine != MACHINE_LOONGARCH64:
        return fail(f"machine is 0x{machine:04X}, expected 0x{MACHINE_LOONGARCH64:04X}")
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt_size = struct.unpack_from("<H", data, pe + 20)[0]
    chars = struct.unpack_from("<H", data, pe + 0x16)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    if magic != PE32_PLUS_MAGIC:
        return fail(f"optional header magic is 0x{magic:03X}, expected PE32+")
    subsystem = struct.unpack_from("<H", data, opt + 0x44)[0]
    if subsystem != EFI_SUBSYSTEM:
        return fail(f"subsystem is {subsystem}, expected {EFI_SUBSYSTEM}")
    entry = struct.unpack_from("<I", data, opt + 16)[0]
    if entry == 0:
        return fail("entry point RVA is zero")
    sect_al = struct.unpack_from("<I", data, opt + 32)[0]
    file_al = struct.unpack_from("<I", data, opt + 36)[0]
    size_image = struct.unpack_from("<I", data, opt + 56)[0]
    size_headers = struct.unpack_from("<I", data, opt + 60)[0]
    if sect_al == 0 or sect_al & (sect_al - 1):
        return fail(f"SectionAlignment 0x{sect_al:X} is not a power of two")
    if file_al == 0 or file_al & (file_al - 1):
        return fail(f"FileAlignment 0x{file_al:X} is not a power of two")
    if chars & IMAGE_FILE_RELOCS_STRIPPED:
        return fail("RELOCS_STRIPPED is set, so the loader cannot relocate the image")

    sect_off = opt + opt_size
    if sect_off + nsec * 40 > size_headers:
        return fail("section table runs past SizeOfHeaders")
    covered = 0
    for i in range(nsec):
        o = sect_off + i * 40
        name = data[o : o + 8].rstrip(b"\0").decode("ascii", "replace")
        vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, o + 8)
        if vaddr % sect_al != 0:
            return fail(f"{name} VirtualAddress 0x{vaddr:X} is not SectionAlignment")
        if rawsize and rawptr % file_al != 0:
            return fail(f"{name} PointerToRawData 0x{rawptr:X} is not FileAlignment")
        if rawsize and rawptr + rawsize > len(data):
            return fail(f"{name} raw data runs past the end of the file")
        if vaddr + max(vsize, rawsize) > size_image:
            return fail(f"{name} ends past SizeOfImage")
        covered = max(covered, vaddr + max(vsize, rawsize))

    reloc_rva, reloc_size = struct.unpack_from("<II", data, opt + 112 + 5 * 8)
    if reloc_rva == 0 or reloc_size == 0:
        return fail("no base relocation (.reloc) directory")
    if reloc_rva + reloc_size > covered:
        return fail(".reloc lies outside the mapped sections")
    body = None
    for i in range(nsec):
        o = sect_off + i * 40
        _, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, o + 8)
        if vaddr <= reloc_rva < vaddr + max(rawsize, 1):
            body = data[rawptr + (reloc_rva - vaddr) : rawptr + (reloc_rva - vaddr) + reloc_size]
            break
    if body is None:
        return fail(".reloc is not backed by raw section data")
    pos = 0
    entries = 0
    while pos + 8 <= len(body):
        page_rva, block_size = struct.unpack_from("<II", body, pos)
        if block_size < 8 or pos + block_size > len(body) or block_size % 2:
            return fail(f"malformed relocation block at offset {pos}")
        if (block_size - 8) % 2:
            return fail(f"relocation block at offset {pos} is not 16-bit aligned")
        for k in range(pos + 8, pos + block_size, 2):
            rtype = struct.unpack_from("<H", body, k)[0] >> 12
            if rtype not in (RELOC_ABSOLUTE, 3):  # ABSOLUTE, HIGHLOW-ish
                return fail(f"unsupported relocation type {rtype} at offset {k}")
        entries += (block_size - 8) // 2
        pos += block_size
    if entries == 0:
        return fail("relocation directory holds no entries")

    print(
        f"[PASS] loongarch-efi: {path} is PE32+ machine 0x{machine:04X} "
        f"subsystem {subsystem} entry 0x{entry:X} .reloc 0x{reloc_rva:X} "
        f"({entries} entries) SizeOfImage 0x{size_image:X}"
    )
    return 0


def main() -> "int":
    parser = argparse.ArgumentParser()
    parser.add_argument("image")
    args = parser.parse_args()
    path = Path(args.image)
    if not path.is_file():
        return fail(f"{path} does not exist")
    return check(path)


if __name__ == "__main__":
    raise SystemExit(main())
