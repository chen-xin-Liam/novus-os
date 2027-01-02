#!/usr/bin/env bash
# Host regression for the NE2000 and RTL8168/8111/8169 network drivers.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -Ifs/novusfs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/eth-driver-selftest.c -o build/tests/eth-driver-selftest
build/tests/eth-driver-selftest
