#!/usr/bin/env bash
# Host regression for NTFS open(O_TRUNC): emptying a file in place instead of
# "unlink the entry, create a new file". See scripts/ntfs-trunc-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/ntfs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ntfs-trunc-selftest.c \
    fs/ntfs/ntfs_core.c fs/ntfs/lznt1.c fs/ntfs/ntfs_dir.c fs/ntfs/ntfs_format.c \
    fs/ntfs/vfs_ntfs.c \
    -o build/tests/ntfs-trunc-selftest
build/tests/ntfs-trunc-selftest
