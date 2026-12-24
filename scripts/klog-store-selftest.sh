#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -DCONFIG_BIOS_BOOT=0 \
    -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/klog-store-selftest.c \
    fs/novusfs/super.c fs/novusfs/balloc.c fs/novusfs/inode.c fs/novusfs/dir.c \
    fs/novusfs/wal.c fs/novusfs/merkle.c fs/novusfs/novusfs.c fs/novusfs/rootfs.c \
    -o build/tests/klog-store-selftest
build/tests/klog-store-selftest
