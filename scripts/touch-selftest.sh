#!/usr/bin/env bash
# Host regression for touch gestures, panel mapping and touch.cfg.
# See scripts/touch-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -Igraphics -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/touch-selftest.c graphics/nd_touch.c \
    kernel/touch_cfg.c -o build/tests/touch-selftest
build/tests/touch-selftest
