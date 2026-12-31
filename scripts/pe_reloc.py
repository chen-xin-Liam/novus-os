#!/usr/bin/env python3
"""Make a LoongArch PE32+ EFI image loadable by UEFI firmware.

Usage: pe_reloc.py <in.efi> <out.efi>

GNU objcopy cannot synthesise a `.reloc` section, so an image converted
from ELF carries RELOCS_STRIPPED and an empty base-relocation directory.
A UEFI loader then has to place the image at its ImageBase, and because the
image is linked at 0 the load fails with EFI_NOT_FOUND before efi_main is
ever entered.

LoongArch code linked with the small/medium code model reaches every symbol
PC-relative (`pcalau12i` + `addi.d`), so the image really is position
independent and needs no fixups. This tool:

  * clears IMAGE_FILE_RELOCS_STRIPPED,
  * appends a `.reloc` section holding one block of ABSOLUTE (type 0)
    entries, which loaders accept as "nothing to fix up here",
  * grows NumberOfSections, SizeOfImage and the base-relocation data
    directory entry to cover it, and
  * rewrites the PE checksum.

The result loads at whatever address the firmware picks.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

SCN_CNT_CODE = 0x00000020
SCN_MEM_EXECUTE = 0x20000000
SCN_MEM_READ = 0x40000000
IMAGE_FILE_RELOCS_STRIPPED = 0x0001
IMAGE_FILE_EXECUTABLE_IMAGE = 0x0002
IMAGE_FILE_LINE_NUMS_STRIPPED = 0x0004
IMAGE_FILE_LOCAL_SYMS_STRIPPED = 0x0008
IMAGE_DIR_BASE_RELOC = 5
ALIGN = 0x1000
# One .reloc block: PageRVA + BlockSize + four ABSOLUTE (type 0) entries.
RELOC_BLOCK = struct.pack("<IIHH", 0x1000, 12, 0x0000, 0x0000)


def align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) // alignment * alignment


def pe_checksum(data: bytes, checksum_off: int) -> int:
    total = 0
    body = data[:checksum_off] + data[checksum_off + 4 :]
    for i in range(0, len(body) - 1, 2):
        total += struct.unpack_from("<H", body, i)[0]
        total = (total & 0xFFFF) + (total >> 16)
    if len(body) & 1:
        total += body[-1]
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return (total + len(body)) & 0xFFFFFFFF


def patch(src: Path, dst: Path) -> int:
    data = bytearray(src.read_bytes())
    if data[:2] != b"MZ":
        print("[FAIL] pe-reloc: missing MZ signature", file=sys.stderr)
        return 1
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe : pe + 4] != b"PE\0\0":
        print("[FAIL] pe-reloc: missing PE signature", file=sys.stderr)
        return 1

    nsec_off = pe + 6
    opt_size_off = pe + 20
    chars_off = pe + 0x16
    nsec = struct.unpack_from("<H", data, nsec_off)[0]
    opt_size = struct.unpack_from("<H", data, opt_size_off)[0]
    opt = pe + 24
    sect_off = opt + opt_size
    size_of_image_off = opt + 56
    checksum_off = opt + 64

    if nsec == 0 or nsec >= 96:
        print("[FAIL] pe-reloc: implausible section count", file=sys.stderr)
        return 1
    # The section table must fit inside SizeOfHeaders. objcopy sizes that to
    # the minimum that covers the existing headers, so there is often no room
    # for another entry; grow the header area and slide the raw data down when
    # that happens, rather than refusing to patch.
    size_of_headers = struct.unpack_from("<I", data, opt + 60)[0]
    needed = align_up(sect_off + (nsec + 1) * 40, 0x200)
    if needed > size_of_headers:
        shift = needed - size_of_headers
        data[size_of_headers:size_of_headers] = b"\0" * shift
        for i in range(nsec):
            o = sect_off + i * 40
            rawptr = struct.unpack_from("<I", data, o + 20)[0]
            if rawptr != 0:
                struct.pack_into("<I", data, o + 20, rawptr + shift)
        struct.pack_into("<I", data, opt + 60, needed)

    last_end = 0
    for i in range(nsec):
        o = sect_off + i * 40
        vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, o + 8)
        last_end = max(last_end, vaddr + align_up(max(vsize, rawsize), ALIGN))

    # Section body: the relocation block, padded to SectionAlignment.
    body_off = align_up(len(data), 0x200)
    body = RELOC_BLOCK
    rawsize = align_up(len(body), 0x200)
    vaddr = align_up(last_end, ALIGN) if last_end else ALIGN

    data.extend(b"\0" * (body_off - len(data)))
    data.extend(body + b"\0" * (rawsize - len(body)))

    name = b".reloc\0\0"
    header = name + struct.pack(
        "<IIIIIIHHI",
        len(body),      # VirtualSize
        vaddr,          # VirtualAddress
        rawsize,        # SizeOfRawData
        body_off,       # PointerToRawData
        0, 0, 0, 0,     # relocations / line numbers / counts
        SCN_CNT_CODE | SCN_MEM_READ,  # data, not executable
    )
    struct.pack_into("<H", data, nsec_off, nsec + 1)
    data[sect_off + nsec * 40 : sect_off + (nsec + 1) * 40] = header

    chars = struct.unpack_from("<H", data, chars_off)[0]
    chars = (chars & ~IMAGE_FILE_RELOCS_STRIPPED) | IMAGE_FILE_EXECUTABLE_IMAGE
    struct.pack_into("<H", data, chars_off, chars)

    struct.pack_into("<I", data, size_of_image_off, vaddr + ALIGN)
    struct.pack_into("<II", data, opt + 112 + IMAGE_DIR_BASE_RELOC * 8, vaddr, len(body))
    struct.pack_into("<I", data, checksum_off, 0)
    struct.pack_into("<I", data, checksum_off, pe_checksum(bytes(data), checksum_off))

    dst.write_bytes(bytes(data))
    print(
        f"[PASS] pe-reloc: {dst} .reloc at RVA 0x{vaddr:04X} "
        f"({len(body)} bytes, {nsec + 1} sections, SizeOfImage 0x{vaddr + ALIGN:04X})"
    )
    return 0


def main() -> "int":
    parser = argparse.ArgumentParser()
    parser.add_argument("src")
    parser.add_argument("dst")
    args = parser.parse_args()
    return patch(Path(args.src), Path(args.dst))


if __name__ == "__main__":
    raise SystemExit(main())
