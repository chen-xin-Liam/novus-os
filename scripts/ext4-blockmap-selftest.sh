#!/usr/bin/env bash
# ext4 block-mapped inode test: a classic block map (no extent header,
# i_blocks != 0) must read through all four levels, must give every data block
# and every indirect block back on delete, and must be refused before any bit
# is cleared when a pointer is outside the volume or names a block twice. A
# write that would need a block the map cannot name is refused without touching
# the inode. Runs entirely in memory with our own formatter.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs/ext4 \
    -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ext4-blockmap-selftest.c \
    fs/ext4/volume.c fs/ext4/alloc.c fs/ext4/inode.c fs/ext4/dir.c \
    fs/ext4/csum.c fs/ext4/format.c fs/ext4/mount.c \
    -o build/tests/ext4-blockmap-selftest
build/tests/ext4-blockmap-selftest
