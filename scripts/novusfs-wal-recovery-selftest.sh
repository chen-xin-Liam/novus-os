#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/novusfs-wal-recovery-selftest.c fs/novusfs/wal.c \
    -o build/tests/novusfs-wal-recovery-selftest
build/tests/novusfs-wal-recovery-selftest
