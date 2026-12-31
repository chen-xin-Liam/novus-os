#!/usr/bin/env bash
# NTFS durability: sync() has to reach the medium, not just the drive's
# write-back cache. See scripts/ntfs-durable-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/ntfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ntfs-durable-selftest.c \
    fs/ntfs/ntfs_core.c fs/ntfs/lznt1.c fs/ntfs/ntfs_dir.c fs/ntfs/ntfs_format.c \
    -o build/tests/ntfs-durable-selftest
build/tests/ntfs-durable-selftest