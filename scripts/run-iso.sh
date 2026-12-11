#!/usr/bin/env bash
# shellcheck source=../configs/host_paths.sh
. "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/../configs/host_paths.sh"
#
# Novus OS - QEMU runner for the live ISO
#
# Boots out/novus-live.iso as a CD-ROM. The firmware reads the El Torito
# boot catalog, exposes the embedded FAT ESP image as a virtual disk and
# starts EFI/BOOT/BOOTX64.EFI from it - the same path a real machine
# takes, which is the whole point of building an ISO rather than booting
# the bare .EFI off a vvfat directory.
#
# Usage: scripts/run-iso.sh [MEM] [DISK] [ISO]
#   MEM   guest memory size, defaults to 4G
#   DISK  optional second drive, e.g. an install target image. Passed
#         through as a raw virtio-blk device. Nothing is written to it
#         unless the live menu's installer is told to.
#   ISO   ISO to boot, defaults to out/novus-live.iso. The testapp build
#         passes out/novus-testapp.iso here.

set -euo pipefail

MEM="${1:-4G}"
DISK="${2:-}"
ISO="${3:-out/novus-live.iso}"

cd "$(dirname "$0")/.."

if [ ! -f "$ISO" ]; then
    echo "$ISO not found. Run 'make iso' or 'make iso-testapp' first." >&2
    exit 1
fi

# The ISO must win the boot order every time. A variables file reused from
# `make run` remembers its hard-disk boot entry, and OVMF then happily starts
# Boot0001 "UEFI QEMU HARDDISK" instead of the El Torito image - the guest
# boots an old disk with no SYSTEM.IMG/ESP.IMG and the installer says the
# payloads are missing. Use a dedicated file and start pristine on each run.
VARS=out/OVMF_VARS_ISO.fd
cp ${OVMF_VARS} "$VARS"

if [ -n "${DISPLAY:-}" ]; then
    DISPLAY_ARGS="-display gtk"
else
    DISPLAY_ARGS="-display none"
fi

DISK_ARGS=()
if [ -n "$DISK" ]; then
    if [ ! -e "$DISK" ]; then
        echo "disk image not found: $DISK" >&2
        exit 1
    fi
    DISK_ARGS=(-drive "format=raw,file=$DISK,if=ide")
fi

# -no-reboot turns a triple fault into an exit instead of a loop, and the
# serial port on stdio is where the live menu and the Merkle report go.
exec qemu-system-x86_64 -machine q35 -smp 2 -m "$MEM" \
    -drive if=pflash,format=raw,readonly=on,file=${OVMF_CODE} \
    -drive if=pflash,format=raw,file="$VARS" \
    -drive "file=$ISO,media=cdrom,if=ide" \
    -boot order=d \
    "${DISK_ARGS[@]}" \
    -serial stdio -no-reboot $DISPLAY_ARGS -net none
