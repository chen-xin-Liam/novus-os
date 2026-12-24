#!/usr/bin/env bash
# ext4 rmdir test: removing an empty directory must give its block and its
# inode back and put the parent's link count where it started. A directory that
# still holds anything must be refused by the back end itself, not only by the
# VFS in front of it, and a directory whose link count does not say "empty" is
# refused instead of half-released. Runs entirely in memory with our own
# formatter, so the bitmaps are the authority.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs/ext4 \
    -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ext4-rmdir-selftest.c \
    fs/ext4/volume.c fs/ext4/alloc.c fs/ext4/inode.c fs/ext4/dir.c \
    fs/ext4/csum.c fs/ext4/format.c fs/ext4/mount.c \
    -o build/tests/ext4-rmdir-selftest
build/tests/ext4-rmdir-selftest
