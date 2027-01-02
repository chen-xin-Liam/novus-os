#!/usr/bin/env bash
# Host regression for boot.cfg preferences and failed-boot diagnostics.
# See scripts/boot-cfg-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/boot-cfg-selftest.c kernel/boot_cfg.c \
    -o build/tests/boot-cfg-selftest
build/tests/boot-cfg-selftest
