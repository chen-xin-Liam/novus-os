#!/usr/bin/env bash
# Host regression for symbolic links through NovusFS + VFS + the mount path
# layer: create/readlink/lstat, follow (relative, absolute, dir, chain),
# dangling/loop refusal, link-only rename/unlink, and persistence across a
# remount. See scripts/vfs-symlink-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/vfs-symlink-selftest.c fs/vfs.c fs/vfs_mount.c \
    fs/novusfs/super.c fs/novusfs/balloc.c fs/novusfs/inode.c \
    fs/novusfs/dir.c fs/novusfs/wal.c fs/novusfs/merkle.c fs/novusfs/novusfs.c \
    fs/novusfs/rootfs.c \
    -o build/tests/vfs-symlink-selftest
build/tests/vfs-symlink-selftest
