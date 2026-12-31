#!/usr/bin/env bash
# Host regression for NTFS free-space reporting: ntfs_statfs() counts $Bitmap,
# the VFS hook is wired, the number tracks writes and deletes across a
# re-mount, and an unreadable bitmap answers "unknown" instead of "0 free".
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/ntfs \
    -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ntfs-statfs-selftest.c \
    fs/ntfs/ntfs_core.c fs/ntfs/lznt1.c fs/ntfs/ntfs_dir.c fs/ntfs/ntfs_format.c \
    fs/ntfs/vfs_ntfs.c -o build/tests/ntfs-statfs-selftest
build/tests/ntfs-statfs-selftest
