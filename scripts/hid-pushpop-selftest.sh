#!/usr/bin/env bash
# Host-side regression for HID Push/Pop global items.
#
# Physical mice, touchpads and composite devices use Push (0xA4) / Pop (0xB4)
# to save and restore Usage Page, Logical Min/Max, Report Size/ID/Count around
# a nested block; QEMU's fixed descriptors never do. Compile the real parser
# with freestanding flags and run both the restore case and the overflow /
# underflow case against it.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Idrivers/usb/hid -Igraphics \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/hid-pushpop-selftest.c drivers/usb/hid/hid.c \
    -o build/tests/hid-pushpop-selftest
build/tests/hid-pushpop-selftest
