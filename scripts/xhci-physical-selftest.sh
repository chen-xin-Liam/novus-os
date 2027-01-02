#!/usr/bin/env bash
# Host regression for the physical-hardware paths in the xHCI driver.
# Compiles the real drivers/usb/xhci/usb.c with fake PCI/LAPIC/MMIO so MSI-X, MSI,
# DMA coherency and retry policy are exercised without a motherboard.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -DCONFIG_NOVUS_PCI=1 -DCONFIG_BIOS_BOOT=0 \
    -Iarch/x86_64/include -Iinclude -Idrivers/usb/xhci -Idrivers/usb/hid -Idrivers/usb/ehci -Idrivers/storage/ahci -Idrivers/storage/nvme -Idrivers/net -Idrivers/gpu/drm -Idrivers/audio -Ikernel -Igraphics -Iwm/novus-wm -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -fwhole-program -Wall -Wextra -Werror \
    -Wno-unused-function scripts/xhci-physical-selftest.c \
    -o build/tests/xhci-physical-selftest
build/tests/xhci-physical-selftest
