#!/usr/bin/env bash
# Host regression for the central animation scheduler and anim.cfg storage.
# See scripts/anim-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -Igraphics -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/anim-selftest.c graphics/nd_anim.c \
    graphics/nd_anim_cfg.c -o build/tests/anim-selftest
build/tests/anim-selftest
