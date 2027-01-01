#!/usr/bin/env bash
# Host regression for the FAT12/16/32 read-write VFS path.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/fat \
    -Ifs/novusfs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/fat-rw-selftest.c \
    fs/fat/fat.c fs/fat/vfs_fat.c -o build/tests/fat-rw-selftest
build/tests/fat-rw-selftest
