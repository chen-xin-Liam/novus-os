#!/usr/bin/env bash
# Boot the LoongArch EFI application under real UEFI firmware in QEMU.
#
# This is the end-to-end proof that the PE32+/LoongArch image is not merely
# well formed but actually loads and runs: the firmware reads
# \EFI\BOOT\BOOTLOONGARCH64.EFI (a name longer than 8.3, so it exercises the
# generated VFAT long-name chain), enters efi_main and prints the CPU
# identity over the serial console.
#
# Requirements: qemu-system-loongarch64 and an EDK2 LoongArch firmware
# (Debian/Ubuntu package qemu-efi-loongarch64). When either is missing the
# test reports SKIP instead of failing, so it can live in a generic CI job.
#
# Usage: bash scripts/loongarch-boot-test.sh [timeout-seconds]
set -euo pipefail
cd "$(dirname "$0")/.."

TIMEOUT="${1:-90}"
WORK="${WORK:-build/loongarch/boot-test}"
FW_CANDIDATES=(
  "/usr/share/qemu-efi-loongarch64/QEMU_EFI.fd"
  "/usr/share/edk2/loongarch64/QEMU_EFI.fd"
)

skip() {
  echo "[SKIP] loongarch-boot: $*"
  exit 0
}

command -v qemu-system-loongarch64 >/dev/null 2>&1 || skip "qemu-system-loongarch64 not installed"
FW=""
for candidate in "${FW_CANDIDATES[@]}"; do
  if [ -f "$candidate" ]; then
    FW="$candidate"
    break
  fi
done
[ -n "$FW" ] || skip "no EDK2 LoongArch firmware (install qemu-efi-loongarch64)"

bash scripts/loongarch-portability.sh >/dev/null
IMAGE="build/loongarch/NOVUS-LOONGARCH64.EFI"
[ -s "$IMAGE" ] || { echo "[FAIL] loongarch-boot: $IMAGE was not built" >&2; exit 1; }

rm -rf "$WORK"
mkdir -p "$WORK"
cp "$FW" "$WORK/QEMU_EFI.fd"
VARS_SRC="$(dirname "$FW")/QEMU_VARS.fd"
if [ -f "$VARS_SRC" ]; then
  cp "$VARS_SRC" "$WORK/vars.fd"
else
  # Without a variable store the firmware boots with built-in defaults.
  cp "$FW" "$WORK/vars.fd"
fi

printf 'fs0:\r\ncd EFI\\BOOT\r\nBOOTLOONGARCH64.EFI\r\n' > "$WORK/startup.nsh"
mkdir -p build/tools
cc -O2 -Wall -Wextra -Werror -Ifs/novusfs tools/mkfat/mkfat.c -o build/tools/mkfat 2>/dev/null \
  || { echo "[FAIL] loongarch-boot: could not build mkfat" >&2; exit 1; }
build/tools/mkfat "$WORK/disk.img" 24 \
  "$IMAGE:EFI/BOOT/BOOTLOONGARCH64.EFI" \
  "$WORK/startup.nsh:STARTUP.NSH" >/dev/null

LOG="$WORK/serial.log"
set +e
timeout "$TIMEOUT" qemu-system-loongarch64 \
  -machine virt -m 1G -cpu la464 \
  -drive if=pflash,format=raw,readonly=on,file="$WORK/QEMU_EFI.fd" \
  -drive if=pflash,format=raw,file="$WORK/vars.fd" \
  -drive file="$WORK/disk.img",format=raw,if=virtio \
  -serial "file:$LOG" -display none -no-reboot >/dev/null 2>&1
set -e

if grep -q "Novus OS: LoongArch (LA64) UEFI bring-up" "$LOG" &&
   grep -q "\[LA64\] port status: UEFI bring-up OK" "$LOG"; then
  echo "[PASS] loongarch-boot: firmware loaded $IMAGE and efi_main ran"
  grep -E '^\[LA64\]|^Novus OS: LoongArch' "$LOG" | head -6
  exit 0
fi

echo "[FAIL] loongarch-boot: the firmware did not reach efi_main" >&2
tail -20 "$LOG" | grep -vE 'PROGRESS CODE|Press ESC' >&2 || true
exit 1
