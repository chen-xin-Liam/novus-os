#!/usr/bin/env bash
# Host regression for rewriting a file on FAT32: a rewrite that does not fit,
# or that a device refuses halfway, must return -1 with the previous bytes,
# size and cluster count intact, and must not change how much space is free;
# a rewrite that does fit must replace the bytes and release the old chain.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/fat \
    -Ifs/novusfs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/fat-write-selftest.c \
    fs/fat/fat.c fs/fat/vfs_fat.c -o build/tests/fat-write-selftest
build/tests/fat-write-selftest
