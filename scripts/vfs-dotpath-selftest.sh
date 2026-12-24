#!/usr/bin/env bash
# Host regression for "." and ".." in the path walk: they belong to the walk,
# not to a back end's directory records, and ".." at a mount point has to
# leave the mounted volume.
# See scripts/vfs-dotpath-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/vfs-dotpath-selftest.c fs/vfs.c \
    fs/vfs_mount.c \
    fs/novusfs/super.c fs/novusfs/balloc.c fs/novusfs/inode.c \
    fs/novusfs/dir.c fs/novusfs/wal.c fs/novusfs/merkle.c fs/novusfs/novusfs.c \
    fs/novusfs/rootfs.c \
    -o build/tests/vfs-dotpath-selftest
build/tests/vfs-dotpath-selftest