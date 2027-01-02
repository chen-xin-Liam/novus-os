#!/usr/bin/env bash
# Host-side regression test for the xHCI composite-HID paths in drivers/usb/xhci/usb.c.
#
# The driver is compiled as-is into the test (scripts/xhci-composite-selftest.c
# includes it), with -fwhole-program so the hardware-only bodies that the test
# never reaches are discarded instead of dragging PCI/DMA symbols into the
# link. What is left is the real parser, the real slot/entry bookkeeping and
# the real port-status register writes, driven against ordinary RAM:
#
#   * a composite device's alternate setting is not a second interface, and a
#     HID interface without an interrupt IN endpoint is not usable;
#   * re-parsing an interface does not inherit the previous interface's report
#     state (pending/length/layout), which would report one interface's bytes
#     under the other's endpoint;
#   * the entry table hands out a recycled slot, raises the high-water mark
#     only for a new tail entry, and a secondary interface always resolves its
#     control pipe through the owner;
#   * the port-status ack writes back only the change bits it owns, keeps PP
#     set and never acknowledges CSC (the hotplug scanner consumes that one).
#
# CONFIG_NOVUS_PCI=1 is required: with it undefined the file compiles its
# "no PCI" stubs instead of the driver and every symbol would be redefined.
set -euo pipefail

cd "$(dirname "$0")/.."

CC="${CC:-}"
if [ -z "$CC" ]; then
    for cand in gcc cc /c/msys64/mingw64/bin/gcc.exe \
        x86_64-w64-mingw32-gcc; do
        if command -v "$cand" >/dev/null 2>&1; then
            CC="$cand"
            break
        fi
    done
fi
if [ -z "$CC" ]; then
    echo "xhci-composite-selftest: no C compiler found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-xhci-composite"
mkdir -p "$OUT_DIR"
"$CC" -DNOVUS_HOSTED_BUILD=1 -DCONFIG_NOVUS_PCI=1 -DCONFIG_BIOS_BOOT=0 \
    -Iarch/x86_64/include -Iinclude -Idrivers/usb/xhci -Idrivers/usb/hid -Idrivers/usb/ehci -Idrivers/storage/ahci -Idrivers/storage/nvme -Idrivers/net -Idrivers/gpu/drm -Idrivers/audio -Ikernel -Igraphics -Iwm -Ifs -Ilib -Iuser \
    -O2 -ffreestanding -fno-builtin -fwhole-program \
    -Wall -Wextra -Wno-unused-function \
    scripts/xhci-composite-selftest.c -o "$OUT_DIR/xhci-composite-selftest"
"$OUT_DIR/xhci-composite-selftest"
echo "xHCI composite: passed"