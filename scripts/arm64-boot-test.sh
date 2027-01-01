#!/usr/bin/env bash
# Boot the ARM64 UEFI applications under real UEFI firmware in QEMU.
#
# Proves the PE32+/ARM64 images load and run under AAVMF:
#   - the bring-up entry prints its CPU/memory report with correct line
#     endings and exits successfully,
#   - the Desktop edition smoke image paints/initializes and reports
#     "[ARM64-SMOKE] desktop ok",
#   - the Server edition smoke image runs the shared management commands
#     (status/services/service/uname) and reports "[ARM64-SMOKE] server ok".
#
# Requirements: qemu-system-aarch64 and an EDK2 ARM64 firmware (AAVMF, from
# the qemu-efi-aarch64 package). Missing prerequisites report SKIP.
#
# Usage: bash scripts/arm64-boot-test.sh [timeout-seconds]
set -euo pipefail
cd "$(dirname "$0")/.."

TIMEOUT="${1:-90}"
SMOKE_TIMEOUT="${SMOKE_TIMEOUT:-60}"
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
DESKTOP_SMOKE="build/arm64/NOVUS-ARM64-DESKTOP-SMOKE.EFI"
SERVER_SMOKE="build/arm64/NOVUS-ARM64-SERVER-SMOKE.EFI"
for img in "$IMAGE" "$DESKTOP_SMOKE" "$SERVER_SMOKE"; do
  [ -s "$img" ] || { echo "[FAIL] arm64-boot: $img was not built" >&2; exit 1; }
done

rm -rf "$WORK"
mkdir -p "$WORK"
cp "$FW" "$WORK/code.fd"
VARS_SRC="$(dirname "$FW")/AAVMF_VARS.fd"
if [ ! -f "$VARS_SRC" ]; then
  VARS_SRC="$FW"
fi
cp "$VARS_SRC" "$WORK/vars.fd"

mkdir -p build/tools
cc -O2 -Wall -Wextra -Werror -Ifs/novusfs tools/mkfat/mkfat.c -o build/tools/mkfat 2>/dev/null \
  || { echo "[FAIL] arm64-boot: could not build mkfat" >&2; exit 1; }

fail() {
  local log="$1"; shift
  echo "[FAIL] arm64-boot: $*" >&2
  if [ -n "$log" ] && [ -f "$log" ]; then
    tail -25 "$log" 2>/dev/null | grep -avE 'PROGRESS CODE|Press ESC' >&2 || true
  fi
  exit 1
}

run_firmware() {
  local image="$1" tag="$2" seconds="$3"
  local esp="$WORK/esp-$tag.img"
  local log="$WORK/serial-$tag.log"
  build/tools/mkfat "$esp" 24 "$image:EFI/BOOT/BOOTAA64.EFI" >/dev/null
  cp "$VARS_SRC" "$WORK/vars.fd"
  set +e
  timeout "$seconds" qemu-system-aarch64 \
    -machine virt -cpu cortex-a72 -m 1G \
    -drive if=pflash,format=raw,readonly=on,file="$WORK/code.fd" \
    -drive if=pflash,format=raw,file="$WORK/vars.fd" \
    -drive file="$esp",format=raw,if=virtio \
    -serial "file:$log" -display none -no-reboot >/dev/null 2>&1
  set -e
  LAST_LOG="$log"
}

check_no_staircase() {
  local log="$1" tag="$2"
  if grep -aE "^ +\[ARM64" "$log" | head -1 | grep -q .; then
    fail "$log" "$tag output is indented mid-line: carriage returns are missing"
  fi
}

check_no_failed_start() {
  local log="$1" tag="$2"
  if grep -aq "failed to start" "$log"; then
    fail "$log" "$tag firmware reported a failed start (efi_main must return EFI_SUCCESS)"
  fi
}

# 1. Bring-up image: original report/exit contract.
run_firmware "$IMAGE" bringup "$TIMEOUT"
LOG="$LAST_LOG"
grep -aq "Novus OS: ARM64 (AArch64) UEFI bring-up" "$LOG" ||
  fail "$LOG" "the firmware did not reach efi_main"
grep -aq "\[ARM64\] port status: UEFI bring-up OK" "$LOG" ||
  fail "$LOG" "efi_main did not print its status line"
# The memory line must carry a real figure: 0 MiB is the fixed-buffer bug.
grep -aqE "\[ARM64\] memory [1-9][0-9]* MiB total" "$LOG" ||
  fail "$LOG" "the memory report is missing or says 0 MiB"
check_no_failed_start "$LOG" "bring-up"
check_no_staircase "$LOG" "bring-up"
echo "[PASS] arm64-boot: firmware loaded $IMAGE and efi_main ran"

# 2. Desktop edition smoke: initializes platform/GOP-or-text fallback and exits.
run_firmware "$DESKTOP_SMOKE" desktop-smoke "$SMOKE_TIMEOUT"
LOG="$LAST_LOG"
grep -aq "Novus OS: ARM64 (AArch64) Desktop Edition" "$LOG" ||
  fail "$LOG" "Desktop edition banner was not printed"
grep -aq "\[ARM64\] image: NOVUS-ARM64-DESKTOP.EFI" "$LOG" ||
  fail "$LOG" "Desktop edition did not identify its image"
grep -aq "\[ARM64-SMOKE\] desktop ok" "$LOG" ||
  fail "$LOG" "Desktop smoke session did not finish"
grep -aqE "\[ARM64\] memory [1-9][0-9]* MiB total" "$LOG" ||
  fail "$LOG" "Desktop memory report is missing or says 0 MiB"
check_no_failed_start "$LOG" "desktop smoke"
check_no_staircase "$LOG" "desktop smoke"
echo "[PASS] arm64-boot: firmware loaded $DESKTOP_SMOKE and Desktop session completed"

# 3. Server edition smoke: exercises the shared command engine and exits.
run_firmware "$SERVER_SMOKE" server-smoke "$SMOKE_TIMEOUT"
LOG="$LAST_LOG"
grep -aq "Novus OS: ARM64 (AArch64) Server Edition" "$LOG" ||
  fail "$LOG" "Server edition banner was not printed"
grep -aq "\[ARM64-SERVER\] image: NOVUS-ARM64-SERVER.EFI" "$LOG" ||
  fail "$LOG" "Server edition did not identify its image"
grep -aq "edition=Server" "$LOG" ||
  fail "$LOG" "Server status command did not run"
grep -aq "netd: running" "$LOG" ||
  fail "$LOG" "Server services command did not list netd"
grep -aq "NovusOS novus-arm64 0.0.2 AArch64" "$LOG" ||
  fail "$LOG" "Server uname command did not run"
grep -aq "\[ARM64-SMOKE\] server ok" "$LOG" ||
  fail "$LOG" "Server smoke session did not finish"
check_no_failed_start "$LOG" "server smoke"
check_no_staircase "$LOG" "server smoke"
echo "[PASS] arm64-boot: firmware loaded $SERVER_SMOKE and Server session completed"

echo "[PASS] arm64-boot: bring-up + Desktop + Server smoke images all executed under AAVMF"
grep -aE '^\[ARM64\]|^Novus OS: ARM64|^\[ARM64-SERVER\]|^\[ARM64-SMOKE\]' "$WORK"/serial-*.log | head -24
