#!/usr/bin/env bash
# Host regression for FAT free-space reporting: the adapter answers SYS_STATFS
# by counting zero entries in the allocation table (FAT12, FAT16 and FAT32),
# entries past cluster_count and clusters 0/1 are not free space, a second call
# re-reads the table, and an unreadable FAT is "unknown" instead of "0 free".
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/fat \
    -Ifs/novusfs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/fat-statfs-selftest.c \
    fs/fat/fat.c fs/fat/vfs_fat.c -o build/tests/fat-statfs-selftest
build/tests/fat-statfs-selftest
