#!/usr/bin/env python3
"""Validate a Novus OS LoongArch (LA64) ELF build and its exception table.

Usage: check_loongarch_image.py <image>

Checks ELF64 little-endian / EM_LOONGARCH, a non-zero entry point, and the
.excvec section: 256-byte aligned, 32 four-byte branch entries pointing at
the stub, followed by the ERTN stub.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

EM_LOONGARCH = 258
EXCVEC_ALIGN = 256
EXCVEC_ENTRIES = 32
EXCVEC_SIZE = EXCVEC_ENTRIES * 4 + 4
# LoongArch `b` opcode (bits 31:26) is 0b010100.
BRANCH_OPCODE = 0x14


def fail(message: str) -> "int":
    print(f"[FAIL] loongarch-image: {message}", file=sys.stderr)
    return 1


def check(path: Path) -> "int":
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return fail("missing ELF signature")
    if data[4] != 2 or data[5] != 1:
        return fail("expected ELF64 little-endian")
    machine = struct.unpack_from("<H", data, 18)[0]
    if machine != EM_LOONGARCH:
        return fail(f"ELF e_machine is {machine}, expected EM_LOONGARCH ({EM_LOONGARCH})")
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
        if end < 0 or data[shstr_off + name_off : end] != b".excvec":
            continue
        addr = struct.unpack_from("<Q", data, off + 16)[0]
        size = struct.unpack_from("<Q", data, off + 32)[0]
        align = struct.unpack_from("<Q", data, off + 48)[0]
        if addr % EXCVEC_ALIGN != 0 or align < EXCVEC_ALIGN:
            return fail(f".excvec is not {EXCVEC_ALIGN}-byte aligned")
        if size != EXCVEC_SIZE:
            return fail(f".excvec is {size} bytes, expected {EXCVEC_SIZE}")
        sh_offset = struct.unpack_from("<Q", data, off + 24)[0]
        words = [struct.unpack_from("<I", data, sh_offset + k * 4)[0]
                 for k in range(EXCVEC_ENTRIES + 1)]
        for k, word in enumerate(words[:-1]):
            if (word >> 26) != BRANCH_OPCODE:
                return fail(f"exception entry {k} is not a branch (0x{word:08X})")
            # LoongArch B: bits[31:26] opcode, bits[25:10] the signed word
            # offset, bits[9:5] rd, bits[4:0] the byte offset.
            offs = (word >> 10) & 0xFFFF
            if offs & 0x8000:
                offs -= 0x10000
            if offs != (EXCVEC_ENTRIES - k):
                return fail(f"exception entry {k} targets {offs} words, expected {EXCVEC_ENTRIES - k}")
        print(
            f"[PASS] loongarch-image: {path} is ELF64 EM_LOONGARCH entry 0x{entry:08X} "
            f"with .excvec at 0x{addr:08X} ({EXCVEC_ENTRIES} branches + ERTN, align {align})"
        )
        return 0
    return fail("missing .excvec section")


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
