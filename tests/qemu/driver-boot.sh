#!/usr/bin/env bash
# QEMU driver boot matrix: IDE, AHCI, NVMe and xHCI USB storage.
#
# Boots the live ISO four times with one disk controller at a time and checks
# the serial log for the desktop and mount markers plus the absence of fatal
# kernel markers. Unlike the legacy qtest.sh, a missing marker is a hard FAIL.
set -euo pipefail

# shellcheck source=configs/host_paths.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/configs/host_paths.sh"
cd "$NOVUS_ROOT"

ISO="${NOVUS_OUT_DIR}/novus-live.iso"
OUT="${NOVUS_OUT_DIR}/qemu/drivers"
TIMEOUT=75
QEMU="${QEMU:-qemu-system-x86_64}"
SCENARIOS=(ide ahci nvme usb)

usage() {
  cat <<'EOF'
usage: tests/qemu/driver-boot.sh [--iso PATH] [--output DIR] [--timeout SEC] [scenario ...]

Scenarios: ide, ahci, nvme, usb (default: all four).
Requires QEMU, OVMF_CODE/OVMF_VARS and an already built live ISO.
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --iso)     ISO="$2"; shift 2 ;;
    --output)  OUT="$2"; shift 2 ;;
    --timeout) TIMEOUT="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    -*)        echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    *)         SCENARIOS=("$@"); break ;;
  esac
done

if [ ! -f "$ISO" ]; then
  echo "driver-boot: missing ISO: $ISO (run 'make iso' first)" >&2
  exit 2
fi
for f in "$OVMF_CODE" "$OVMF_VARS"; do
  if [ ! -f "$f" ]; then
    echo "driver-boot: missing OVMF file: $f" >&2
    exit 2
  fi
done
command -v "$QEMU" >/dev/null || { echo "driver-boot: no QEMU: $QEMU" >&2; exit 2; }

mkdir -p "$OUT"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
qemu-img create -f raw "$work/disk.img" 64M >/dev/null 2>&1
cp "$OVMF_VARS" "$work/ovmf.fd"

boot_args() {
  case "$1" in
    ide)  printf '%s' "-drive if=ide,index=0,media=disk,format=raw,file=$work/disk.img" ;;
    ahci) printf '%s' "-device ahci,id=ahci -drive if=none,format=raw,file=$work/disk.img,id=d0 -device ide-hd,bus=ahci.0,drive=d0" ;;
    nvme) printf '%s' "-drive if=none,format=raw,file=$work/disk.img,id=nv -device nvme,drive=nv,serial=test" ;;
    usb)  printf '%s' "-device qemu-xhci,id=xhci -drive if=none,format=raw,file=$work/disk.img,id=u0 -device usb-storage,bus=xhci.0,drive=u0" ;;
    *)    return 1 ;;
  esac
}

fail=0
printf '%-8s %-8s %s\n' SCENARIO RESULT DETAIL
printf '%-8s %-8s %s\n' -------- ------ ------
for sc in "${SCENARIOS[@]}"; do
  extra=$(boot_args "$sc") || { echo "unknown scenario: $sc" >&2; exit 2; }
  log="$OUT/serial-$sc.log"
  # Copy fresh NVRAM per scenario so a failed boot never poisons the next one.
  cp "$OVMF_VARS" "$work/ovmf.fd"
  timeout "$TIMEOUT" "$QEMU" -machine pc -smp 2 -m 4G \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
    -drive if=pflash,format=raw,file="$work/ovmf.fd" \
    -cdrom "$ISO" -boot order=d -display none \
    -serial file:"$log" -no-reboot -net none $extra \
    >"$OUT/qemu-$sc.stdout.log" 2>"$OUT/qemu-$sc.stderr.log" || true

  # Serial logs contain CR/NUL padding from the guest UART; strip before grep.
  mount=$(tr -d '\r\0' < "$log" | grep -m1 -E '\[BOOT\] mounts applied|\[MOUNT\] ' || true)
  desktop=$(tr -d '\r\0' < "$log" | grep -m1 '\[ND\] demo desktop painted' || true)
  fatal=$(tr -d '\r\0' < "$log" | grep -m1 -E '\[FATAL\]|\[TRAP\] kernel fault|\[HALT\] panic' || true)
  if [ -n "$mount" ] && [ -n "$desktop" ] && [ -z "$fatal" ]; then
    printf '%-8s %-8s %s\n' "$sc" PASS "$mount"
  else
    reason="missing boot marker (mounts/desktop)"
    [ -n "$fatal" ] && reason="fatal: $fatal"
    printf '%-8s %-8s %s\n' "$sc" FAIL "$reason (see $log)"
    fail=$((fail + 1))
  fi
done

if [ "$fail" -ne 0 ]; then
  echo "driver-boot: $fail scenario(s) failed" >&2
  exit 1
fi
echo "driver-boot: all scenarios passed (artifacts: $OUT)"
