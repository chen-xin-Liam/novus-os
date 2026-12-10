#!/usr/bin/env bash
# ext4 block-mapped inode test: an inode whose blocks live in a classic block
# map (no extent header, i_blocks != 0) must not be deleted as if it owned
# nothing - the name and the blocks stay in place until something that can free
# them runs. Runs entirely in memory with our own formatter.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -Iarch/x86_64/include -Ikernel -Ifs/ext4 \
    -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ext4-blockmap-selftest.c \
    fs/ext4/volume.c fs/ext4/alloc.c fs/ext4/inode.c fs/ext4/dir.c \
    fs/ext4/csum.c fs/ext4/format.c fs/ext4/mount.c \
    -o build/tests/ext4-blockmap-selftest
build/tests/ext4-blockmap-selftest
