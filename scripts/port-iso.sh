#!/usr/bin/env bash
# Build a non-x86_64 port ISO image (arm64 or riscv64).
#
# Usage:
#   bash scripts/port-iso.sh arm64        -> out/novus-arm64.iso (Desktop)
#   bash scripts/port-iso.sh arm64-server -> out/novus-arm64-server.iso (Server)
#   bash scripts/port-iso.sh riscv64      -> out/novus-riscv64.iso
#   bash scripts/port-iso.sh loongarch    -> out/novus-loongarch.iso
#
# The ISO reuses the normal mkfat + mkiso toolchain. The ESP carries the
# architecture-specific firmware fallback path:
#   arm64   : EFI/BOOT/BOOTAA64.EFI (PE32+ / ARM64, UEFI bootable Desktop)
#   arm64-server : EFI/BOOT/BOOTAA64.EFI (PE32+ / ARM64, UEFI bootable Server)
#   riscv64 : EFI/BOOT/BOOTRV64.ELF (ELF64 EM_RISCV, not yet UEFI-bootable;
#             lld-link has no /machine:riscv64, see docs/RISC-V 移植说明.md)
#   loongarch : EFI/BOOT/BOOTLOONGARCH64.EFI (PE32+/LoongArch; this one is a
#             real UEFI-bootable image, see docs/LoongArch 移植说明.md)
#
# Only the portable UEFI bring-up baseline is packaged: neither port has a
# kernel core yet, so these ISOs are build/portability artifacts, not
# installable Novus OS releases.
set -euo pipefail
cd "$(dirname "$0")/.."

ARCH_NAME="${1:-}"
case "$ARCH_NAME" in
  arm64)
    BOOT_FILE="BOOTAA64.EFI"
    PAYLOAD="build/arm64/NOVUS-ARM64-DESKTOP.EFI"
    ISO="out/novus-arm64.iso"
    ESP="build/arm64/port-esp.img"
    VOL="NOVUS_ARM64"
    if [ "${PORT_ISO_SKIP_BUILD:-0}" != "1" ]; then
      bash scripts/arm64-portability.sh
    fi
    ;;
  arm64-server)
    BOOT_FILE="BOOTAA64.EFI"
    PAYLOAD="build/arm64/NOVUS-ARM64-SERVER.EFI"
    ISO="out/novus-arm64-server.iso"
    ESP="build/arm64/port-server-esp.img"
    VOL="NOVUS_ARM64_SERVER"
    if [ "${PORT_ISO_SKIP_BUILD:-0}" != "1" ]; then
      bash scripts/arm64-portability.sh
    fi
    ;;
  loongarch)
    BOOT_FILE="BOOTLOONGARCH64.EFI"
    PAYLOAD="build/loongarch/NOVUS-LOONGARCH64.EFI"
    ISO="out/novus-loongarch.iso"
    ESP="build/loongarch/port-esp.img"
    VOL="NOVUS_LOONGARCH"
    bash scripts/loongarch-portability.sh
    ;;
  riscv64)
    BOOT_FILE="BOOTRV64.ELF"
    PAYLOAD="build/riscv64/NOVUS-RISCV64.elf"
    ISO="out/novus-riscv64.iso"
    ESP="build/riscv64/port-esp.img"
    VOL="NOVUS_RISCV64"
    bash scripts/riscv64-portability.sh
    ;;
  *)
    echo "usage: $0 <arm64|arm64-server|riscv64|loongarch>" >&2
    exit 2
    ;;
esac

mkdir -p build/tools out
cc -O2 -Wall -Wextra -Werror -Ifs/novusfs tools/mkiso/mkiso.c -o build/tools/mkiso
cc -O2 -Wall -Wextra -Werror -Ifs/novusfs tools/mkfat/mkfat.c -o build/tools/mkfat
build/tools/mkfat "$ESP" 24 "$PAYLOAD:EFI/BOOT/$BOOT_FILE"
build/tools/mkiso "$ISO" "$ESP" "$VOL" \
  --boot-file "$BOOT_FILE" \
  --file "EFI/BOOT/$BOOT_FILE" "$PAYLOAD"

echo "port-iso: $ISO ($(wc -c < "$ISO") bytes, /EFI/BOOT/$BOOT_FILE)"
