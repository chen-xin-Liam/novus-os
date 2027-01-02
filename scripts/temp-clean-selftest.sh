#!/usr/bin/env bash
# Host regression for kernel/temp_clean.c (temp/cache cleanup policy engine).
# See scripts/temp-clean-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/temp-clean-selftest.c kernel/temp_clean.c \
    -o build/tests/temp-clean-selftest
build/tests/temp-clean-selftest
