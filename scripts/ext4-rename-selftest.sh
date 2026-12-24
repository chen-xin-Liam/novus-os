#!/usr/bin/env bash
# ext4 rename test: the back end had no rename at all, so `mv` inside an ext4
# volume copy-and-deleted. Renaming a file must keep its bytes, its inode and
# the block count; moving a directory must repoint its ".." and move one link
# count from the old parent to the new one; a destination name is replaced (and
# its blocks freed) only when it is a file; a directory cannot enter its own
# subtree, "." and ".." are refused, and a type clash is refused in both
# directions. Runs entirely in memory with our own formatter, so the bitmaps
# are the authority.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs/ext4 \
    -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ext4-rename-selftest.c \
    fs/ext4/volume.c fs/ext4/alloc.c fs/ext4/inode.c fs/ext4/dir.c \
    fs/ext4/csum.c fs/ext4/format.c fs/ext4/mount.c \
    -o build/tests/ext4-rename-selftest
build/tests/ext4-rename-selftest
