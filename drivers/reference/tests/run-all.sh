#!/usr/bin/env bash
# Build and run every host unit test of the standalone reference drivers.
#
# These drivers are not linked into NOVUS.EFI; this script is their only
# automated gate. Run it from anywhere:
#   bash drivers/reference/tests/run-all.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$ROOT"
CC="${CC:-cc}"
OUT="${OUT:-$ROOT/build/reference-tests}"
mkdir -p "$OUT"

INC=(-Iarch/x86_64/include -Igraphics -Idrivers/reference/include)
FLAGS=(-std=c11 -Wall -Wextra -Werror -O2)

run_case() {
  local name="$1"; shift
  local src="$1"; shift
  echo "== $name"
  "$CC" "${FLAGS[@]}" "${INC[@]}" "$@" "$src" -o "$OUT/$name"
  "$OUT/$name"
}

run_case test_input drivers/reference/tests/test_input.c \
  -Idrivers/reference/input \
  drivers/reference/input/ps2_ctrl.c \
  drivers/reference/input/ps2_kbd.c \
  drivers/reference/input/ps2_mouse.c \
  drivers/reference/input/hid_boot.c

run_case test_display drivers/reference/tests/test_display.c \
  -Idrivers/reference/display \
  drivers/reference/display/surface.c \
  drivers/reference/display/gop_fb.c \
  drivers/reference/display/vga_console.c

run_case test_block drivers/reference/tests/test_block.c \
  -Idrivers/reference/block \
  drivers/reference/block/blk_common.c \
  drivers/reference/block/ide_pio.c \
  drivers/reference/block/ahci.c \
  drivers/reference/block/nvme.c

run_case test_cpu_mem drivers/reference/tests/test_cpu_mem.c \
  -Idrivers/reference/cpu -Idrivers/reference/memory \
  drivers/reference/cpu/acpi_madt.c \
  drivers/reference/cpu/smp_ap.c \
  drivers/reference/memory/pmm_buddy.c

run_case test_bus_irq drivers/reference/tests/test_bus_irq.c \
  -Idrivers/reference/bus -Idrivers/reference/irq -Idrivers/reference/cpu \
  drivers/reference/bus/pci.c \
  drivers/reference/irq/ioapic.c

run_case test_net_e1000 drivers/reference/tests/test_net_e1000.c \
  -Idrivers/reference/bus -Idrivers/reference/net \
  drivers/reference/net/e1000.c

echo "reference: all driver tests passed"
