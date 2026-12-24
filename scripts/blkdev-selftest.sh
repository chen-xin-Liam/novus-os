#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel \
    -O2 -ffreestanding -fno-builtin -ffunction-sections -fdata-sections \
    -Wall -Wextra -DCONFIG_BIOS_BOOT=0 \
    scripts/blkdev-selftest.c kernel/blkdev.c scripts/host_stubs.c \
    -Wl,--gc-sections -o build/tests/blkdev-selftest
build/tests/blkdev-selftest
