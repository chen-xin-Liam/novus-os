#!/usr/bin/env bash
# Boot the ARM64 EFI application under real UEFI firmware in QEMU.
#
# Proves the PE32+/ARM64 image loads and runs, and pins the three things the
# serial log used to get wrong:
#   - line endings (a bare '\n' left the cursor mid-line and turned the output
#     into a staircase over a serial terminal),
#   - the memory report (a fixed 64-descriptor buffer made GetMemoryMap return
#     EFI_BUFFER_TOO_SMALL, which was printed as "0 bytes" on a machine with
#     over a gigabyte),
#   - the exit status (EFI_UNSUPPORTED made firmware print "failed to start ...
#     Unsupported" and then "No bootable option or device was found").
#
# Requirements: qemu-system-aarch64 and an EDK2 ARM64 firmware (AAVMF, from
# the qemu-efi-aarch64 package). Missing prerequisites report SKIP.
#
# Usage: bash scripts/arm64-boot-test.sh [timeout-seconds]
set -euo pipefail
cd "$(dirname "$0")/.."

TIMEOUT="${1:-90}"
WORK="${WORK:-build/arm64/boot-test}"
FW_DIRS=(
  "/usr/share/AAVMF"
  "/usr/share/qemu-efi-aarch64"
  "/usr/share/edk2/aarch64"
)

skip() {
  echo "[SKIP] arm64-boot: $*"
  exit 0
}

command -v qemu-system-aarch64 >/dev/null 2>&1 || skip "qemu-system-aarch64 not installed"
FW=""
for dir in "${FW_DIRS[@]}"; do
  for candidate in "$dir/AAVMF_CODE.fd" "$dir/QEMU_EFI.fd"; do
    if [ -f "$candidate" ]; then
      FW="$candidate"
      break 2
    fi
  done
done
[ -n "$FW" ] || skip "no EDK2 ARM64 firmware (install qemu-efi-aarch64)"

bash scripts/arm64-portability.sh >/dev/null
IMAGE="build/arm64/NOVUS-ARM64.EFI"
[ -s "$IMAGE" ] || { echo "[FAIL] arm64-boot: $IMAGE was not built" >&2; exit 1; }

rm -rf "$WORK"
mkdir -p "$WORK"
cp "$FW" "$WORK/code.fd"
VARS_SRC="$(dirname "$FW")/AAVMF_VARS.fd"
if [ -f "$VARS_SRC" ]; then
  cp "$VARS_SRC" "$WORK/vars.fd"
else
  cp "$FW" "$WORK/vars.fd"
fi

mkdir -p build/tools
cc -O2 -Wall -Wextra -Werror -Ifs/novusfs tools/mkfat/mkfat.c -o build/tools/mkfat 2>/dev/null \
  || { echo "[FAIL] arm64-boot: could not build mkfat" >&2; exit 1; }
build/tools/mkfat "$WORK/esp.img" 24 \
  "$IMAGE:EFI/BOOT/BOOTAA64.EFI" >/dev/null

LOG="$WORK/serial.log"
set +e
timeout "$TIMEOUT" qemu-system-aarch64 \
  -machine virt -cpu cortex-a72 -m 1G \
  -drive if=pflash,format=raw,readonly=on,file="$WORK/code.fd" \
  -drive if=pflash,format=raw,file="$WORK/vars.fd" \
  -drive file="$WORK/esp.img",format=raw,if=virtio \
  -serial "file:$LOG" -display none -no-reboot >/dev/null 2>&1
set -e

fail() {
  echo "[FAIL] arm64-boot: $*" >&2
  tail -20 "$LOG" 2>/dev/null | grep -avE 'PROGRESS CODE|Press ESC' >&2 || true
  exit 1
}

grep -aq "Novus OS: ARM64 (AArch64) UEFI bring-up" "$LOG" ||
  fail "the firmware did not reach efi_main"
grep -aq "\[ARM64\] port status: UEFI bring-up OK" "$LOG" ||
  fail "efi_main did not print its status line"
# The memory line must carry a real figure: 0 MiB is the fixed-buffer bug.
grep -aqE "\[ARM64\] memory [1-9][0-9]* MiB total" "$LOG" ||
  fail "the memory report is missing or says 0 MiB"
grep -aq "failed to start" "$LOG" &&
  fail "firmware reported a failed start (efi_main must return EFI_SUCCESS)"
# A staircase is what a missing carriage return looks like: the second line
# then starts at a column greater than zero instead of at the line start.
if grep -aE "^ +\[ARM64\]" "$LOG" | head -1 | grep -q .; then
  fail "output is indented mid-line: carriage returns are missing"
fi

echo "[PASS] arm64-boot: firmware loaded $IMAGE and efi_main ran"
grep -aE '^\[ARM64\]|^Novus OS: ARM64' "$LOG" | head -6
