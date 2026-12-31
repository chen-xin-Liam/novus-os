#!/usr/bin/env bash
# NTFS directory time and index-entry timestamps: see scripts/ntfs-dir-time-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/ntfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ntfs-dir-time-selftest.c \
    fs/ntfs/ntfs_core.c fs/ntfs/lznt1.c fs/ntfs/ntfs_dir.c fs/ntfs/ntfs_format.c \
    -o build/tests/ntfs-dir-time-selftest
build/tests/ntfs-dir-time-selftest
