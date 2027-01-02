#!/usr/bin/env bash
# Host regression for the global hotkey framework and hotkeys.cfg persistence.
# See scripts/hotkey-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs -Igraphics \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/hotkey-selftest.c graphics/nd_hotkey.c kernel/hotkey_cfg.c \
    -o build/tests/hotkey-selftest
build/tests/hotkey-selftest
