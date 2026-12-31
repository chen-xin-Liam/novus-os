#!/usr/bin/env python3
"""Validate a Novus OS RISC-V 64-bit ELF build and its vectored trap table.

Usage: check_riscv64_image.py <image>

Checks ELF64 little-endian / EM_RISCV, a non-zero entry point, and the
.trap section: 256-byte aligned, 16 four-byte vectored entries (each a jal
pointing at the stub) followed by the four-byte MRET stub.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

EM_RISCV = 243
TRAP_ALIGN = 256
TRAP_ENTRIES = 16
TRAP_SIZE = TRAP_ENTRIES * 4 + 4
MRET = 0x30200073


def fail(message: str) -> "int":
    print(f"[FAIL] riscv64-image: {message}", file=sys.stderr)
    return 1


def check(path: Path) -> "int":
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return fail("missing ELF signature")
    if data[4] != 2 or data[5] != 1:
        return fail("expected ELF64 little-endian")
    machine = struct.unpack_from("<H", data, 18)[0]
    if machine != EM_RISCV:
        return fail(f"ELF e_machine is {machine}, expected EM_RISCV ({EM_RISCV})")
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
        if end < 0 or data[shstr_off + name_off : end] != b".trap":
            continue
        addr = struct.unpack_from("<Q", data, off + 16)[0]
        size = struct.unpack_from("<Q", data, off + 32)[0]
        align = struct.unpack_from("<Q", data, off + 48)[0]
        if addr % TRAP_ALIGN != 0 or align < TRAP_ALIGN:
            return fail(f".trap is not {TRAP_ALIGN}-byte aligned")
        if size != TRAP_SIZE:
            return fail(f".trap is {size} bytes, expected {TRAP_SIZE}")
        sh_offset = struct.unpack_from("<Q", data, off + 24)[0]
        words = [struct.unpack_from("<I", data, sh_offset + k * 4)[0]
                 for k in range(TRAP_ENTRIES + 1)]
        if words[-1] != MRET:
            return fail(f"trap stub is 0x{words[-1]:08x}, expected MRET")
        for k, word in enumerate(words[:-1]):
            if (word & 0x7F) != 0x6F:  # jal
                return fail(f"trap entry {k} is not a jal (0x{word:08x})")
            imm = ((word >> 31) & 1) << 20 | ((word >> 12) & 0xFF) << 12 | \
                  ((word >> 20) & 1) << 11 | ((word >> 21) & 0x3FF) << 1
            if imm != (TRAP_ENTRIES - k) * 4:
                return fail(f"trap entry {k} targets 0x{imm:x}, expected 0x{(TRAP_ENTRIES - k) * 4:x}")
        print(
            f"[PASS] riscv64-image: {path} is ELF64 EM_RISCV entry 0x{entry:08X} "
            f"with .trap at 0x{addr:08X} ({TRAP_ENTRIES} vectored entries + MRET, align {align})"
        )
        return 0
    return fail("missing .trap section")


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
