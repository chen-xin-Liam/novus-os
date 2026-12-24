#!/usr/bin/env bash
# Host regression for vfs_space_path() (what the shell's `df` asks the kernel):
# the root's total is the data area, free matches the allocator exactly before
# and after a five-block write, removing the file gives every block back, a
# missing path answers -1 without touching the caller's storage, and the numbers
# survive a remount. See scripts/vfs-space-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/vfs-space-selftest.c fs/vfs.c fs/vfs_mount.c \
    fs/novusfs/super.c fs/novusfs/balloc.c fs/novusfs/inode.c \
    fs/novusfs/dir.c fs/novusfs/wal.c fs/novusfs/merkle.c fs/novusfs/novusfs.c \
    fs/novusfs/rootfs.c \
    -o build/tests/vfs-space-selftest
build/tests/vfs-space-selftest
