#!/usr/bin/env python3
"""Validate an ARM64 / RISC-V port ISO produced by scripts/port-iso.sh.

Usage: check_port_iso.py <iso> <arm64|riscv64|loongarch>

Checks the ISO 9660 descriptors, the El Torito UEFI boot entry, the embedded
FAT ESP, and the published /EFI/BOOT/<bootfile> payload (PE32+ ARM64 or
ELF64 RISC-V).
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

SECTOR = 2048
MAGICS = {
    "arm64": ("BOOTAA64.EFI", b"MZ"),
    "arm64-server": ("BOOTAA64.EFI", b"MZ"),
    "riscv64": ("BOOTRV64.ELF", b"\x7fELF"),
    "loongarch": ("BOOTLOONGARCH64.EFI", b"MZ"),
}


def fail(message: str) -> "int":
    print(f"[FAIL] port-iso: {message}", file=sys.stderr)
    return 1


def find_dir_entry(data: bytes, dir_lba: int, name: str) -> "tuple[int, int] | None":
    base = dir_lba * SECTOR
    size = struct.unpack_from("<I", data, base + 10)[0]
    pos = base
    while pos < base + size:
        length = data[pos]
        if length == 0:
            pos = (pos + SECTOR) - (pos % SECTOR)
            continue
        name_len = data[pos + 32]
        entry = data[pos + 33 : pos + 33 + name_len]
        if entry == name.encode("ascii"):
            lba = struct.unpack_from("<I", data, pos + 2)[0]
            sz = struct.unpack_from("<I", data, pos + 10)[0]
            return lba, sz
        if name_len > 1 and entry == name.encode("utf-16-be"):
            lba = struct.unpack_from("<I", data, pos + 2)[0]
            sz = struct.unpack_from("<I", data, pos + 10)[0]
            return lba, sz
        pos += length
    return None


def check(path: Path, arch: str) -> "int":
    boot_name, magic = MAGICS[arch]
    data = path.read_bytes()
    if len(data) < SECTOR * 20:
        return fail("ISO is too small")
    if data[16 * SECTOR + 1 : 16 * SECTOR + 6] != b"CD001":
        return fail("missing ISO 9660 primary volume descriptor")
    boot_desc = None
    for s in range(17, 20):
        if data[s * SECTOR] == 0 and data[s * SECTOR + 1 : s * SECTOR + 6] == b"CD001":
            boot_desc = s
            break
    if boot_desc is None:
        return fail("missing boot record volume descriptor")
    catalog_lba = struct.unpack_from("<I", data, boot_desc * SECTOR + 71)[0]
    cat = catalog_lba * SECTOR
    if cat + SECTOR > len(data) or data[cat] != 0x01:
        return fail("missing El Torito validation entry")
    if data[cat + 32] != 0x91 or data[cat + 33] != 0xEF:
        return fail("El Torito section is not UEFI (0xEF)")
    if data[cat + 64] != 0x88 or data[cat + 65] != 0x00:
        return fail("El Torito boot entry is not bootable/no-emulation")
    esp_lba = struct.unpack_from("<I", data, cat + 64 + 8)[0]
    esp_sectors = struct.unpack_from("<H", data, cat + 64 + 6)[0]
    esp = esp_lba * SECTOR
    if esp + esp_sectors * 512 > len(data):
        return fail("embedded ESP extends past the ISO")
    if not (data[esp] == 0xEB and data[esp + 2] == 0x90):
        return fail("embedded ESP is not a FAT boot sector")

    # The published tree lives in the primary descriptor (8.3 names) and in
    # the Joliet descriptor (real names). BOOTLOONGARCH64.EFI is longer than
    # 8.3, so the lookup has to go through Joliet.
    root_lba = struct.unpack_from("<I", data, 17 * SECTOR + 156 + 2)[0]
    efi_dir = find_dir_entry(data, root_lba, "EFI")
    if efi_dir is None:
        return fail("ISO has no /EFI directory in the Joliet tree")
    boot_dir = find_dir_entry(data, efi_dir[0], "BOOT")
    if boot_dir is None:
        return fail("ISO has no /EFI/BOOT directory in the Joliet tree")
    payload = find_dir_entry(data, boot_dir[0], boot_name)
    if payload is None:
        return fail(f"ISO has no /EFI/BOOT/{boot_name} in the Joliet tree")
    lba, size = payload
    spec = boot_name
    if size < 4 or data[lba * SECTOR : lba * SECTOR + len(magic)] != magic:
        return fail(f"/EFI/BOOT/{spec} has no {arch} image magic")
    print(
        f"[PASS] port-iso: {path} ({arch}) El Torito UEFI -> ESP LBA {esp_lba}, "
        f"/EFI/BOOT/{spec} {size} bytes, magic {magic.hex()}"
    )
    return 0


def main() -> "int":
    parser = argparse.ArgumentParser()
    parser.add_argument("iso")
    parser.add_argument("arch", choices=sorted(MAGICS))
    args = parser.parse_args()
    path = Path(args.iso)
    if not path.is_file():
        return fail(f"{path} does not exist")
    return check(path, args.arch)


if __name__ == "__main__":
    raise SystemExit(main())
