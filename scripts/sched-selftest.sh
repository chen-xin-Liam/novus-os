#!/usr/bin/env bash
# Host regression for the scheduler's foreground slice policy.
#
# This test has existed since the scheduler gained foreground weighting but has
# never linked: kernel/sched.c references LAPIC/CR3/GDT/IPC/uid helpers that a
# host build has no bodies for. It is run here with those stubbed out in
# scripts/sched-selftest.c, so the 8:4 slice and 80:40 share assertions are now
# actually enforced on every CI run.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Idrivers/usb/xhci -Idrivers/usb/hid -Idrivers/storage/ahci -Idrivers/storage/nvme -Idrivers/net -Idrivers/gpu/drm -Idrivers/audio -Ikernel -Igraphics -Iwm/novus-wm -Ifs \
    -Ifs/novusfs -Ifs/fat -Ifs/iso9660 -Isecurity/nkm -Isecurity/novu \
    -Isecurity/tls -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_SCHED=1 -DCONFIG_NOVUS_DISPLAY=1 \
    -DCONFIG_NOVUS_NOVUSFS=1 -DCONFIG_NOVUS_WAL=1 -DCONFIG_NOVUS_NKM=1 \
    scripts/sched-selftest.c -o build/tests/sched-selftest
build/tests/sched-selftest
