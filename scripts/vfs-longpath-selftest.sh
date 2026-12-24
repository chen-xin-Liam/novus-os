#!/usr/bin/env bash
# Host regression for the VFS path-length gate: a path that does not fit
# VFS_PATH_MAX must be refused instead of shortened (a shortened name is a
# different entry, and a write used to land on it), and mkdir_path must not
# create a tree that no later call can name. See scripts/vfs-longpath-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/vfs-longpath-selftest.c fs/vfs.c \
    fs/novusfs/super.c fs/novusfs/balloc.c fs/novusfs/inode.c \
    fs/novusfs/dir.c fs/novusfs/wal.c fs/novusfs/merkle.c fs/novusfs/novusfs.c \
    fs/novusfs/rootfs.c \
    -o build/tests/vfs-longpath-selftest
build/tests/vfs-longpath-selftest
