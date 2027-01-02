#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel \
    -O2 -ffreestanding -fno-builtin -ffunction-sections -fdata-sections \
    -Wall -Wextra -DCONFIG_BIOS_BOOT=0 \
    scripts/nvme-queue-selftest.c scripts/host_stubs.c \
    drivers/storage/smart.c \
    -Wl,--gc-sections -o build/tests/nvme-queue-selftest
build/tests/nvme-queue-selftest
