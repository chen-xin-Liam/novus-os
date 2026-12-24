#!/usr/bin/env bash
# Host regression for open(O_TRUNC) through the VFS: a file that is emptied must
# report size 0, read nothing, give every block back exactly once, take a
# shorter write without keeping the old tail, survive a remount, refuse a
# directory or a missing inode, and stay untouched when the cleared inode cannot
# be written. See scripts/vfs-trunc-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/vfs-trunc-selftest.c fs/vfs.c \
    fs/novusfs/super.c fs/novusfs/balloc.c fs/novusfs/inode.c \
    fs/novusfs/dir.c fs/novusfs/wal.c fs/novusfs/merkle.c fs/novusfs/novusfs.c \
    fs/novusfs/rootfs.c \
    -o build/tests/vfs-trunc-selftest
build/tests/vfs-trunc-selftest
