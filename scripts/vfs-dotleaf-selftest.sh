#!/usr/bin/env bash
# Host regression for dot-entry leaves: "." and ".." resolve like entries, but
# remove and rename must refuse them as a leaf instead of clearing a
# directory's own records (NovusFS stores both on disk).
# See scripts/vfs-dotleaf-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/vfs-dotleaf-selftest.c fs/vfs.c \
    fs/vfs_mount.c \
    fs/novusfs/super.c fs/novusfs/balloc.c fs/novusfs/inode.c \
    fs/novusfs/dir.c fs/novusfs/wal.c fs/novusfs/merkle.c fs/novusfs/novusfs.c \
    fs/novusfs/rootfs.c \
    -o build/tests/vfs-dotleaf-selftest
build/tests/vfs-dotleaf-selftest
