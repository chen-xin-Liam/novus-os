#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
flags=(-DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Idrivers/usb/xhci -Idrivers/usb/hid -Idrivers/storage/ahci -Idrivers/storage/nvme -Idrivers/net -Idrivers/gpu/drm -Idrivers/audio -Ikernel -Isecurity/novu -Igraphics -Iwm/novus-wm
       -Ifs -Ifs/novusfs
       -O2 -ffreestanding -fno-builtin -fwhole-program -fno-pie
       -ffunction-sections -fdata-sections -Wall -Wextra -Werror)
link=(-Wl,--gc-sections -no-pie)
case "$("$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -dumpmachine)" in
    *mingw*) link+=(-Wl,--image-base,0x400000 -Wl,--disable-dynamicbase) ;;
esac

mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 "${flags[@]}" -DCONFIG_NOVUS_NET=1 -DCONFIG_NOVUS_IRQ=1 \
    scripts/irq-selftest.c "${link[@]}" -o build/tests/irq-selftest.exe
build/tests/irq-selftest.exe
bash scripts/sched-selftest.sh
