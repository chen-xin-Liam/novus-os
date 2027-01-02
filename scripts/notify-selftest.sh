#!/usr/bin/env bash
# Host regression for the notification center core and notify.cfg persistence.
# See scripts/notify-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -Igraphics -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/notify-selftest.c graphics/nd_notify.c \
    kernel/notify_cfg.c -o build/tests/notify-selftest
build/tests/notify-selftest
