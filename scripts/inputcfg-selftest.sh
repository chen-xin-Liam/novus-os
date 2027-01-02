#!/usr/bin/env bash
# Host regression for mouse/keyboard input settings and input.cfg persistence.
# See scripts/inputcfg-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs -Igraphics \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/inputcfg-selftest.c graphics/nd_inputcfg.c kernel/input_cfg.c \
    -o build/tests/inputcfg-selftest
build/tests/inputcfg-selftest
