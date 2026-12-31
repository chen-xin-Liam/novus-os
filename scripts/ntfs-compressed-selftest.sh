#!/usr/bin/env bash
# Host regression for NTFS streams whose bytes on the medium are not the file's
# bytes (attribute flags 0x0001 LZNT1-compressed, 0x4000 EFS-encrypted).
#
# The driver never looked at the flags: a compressed file's runlist is an
# ordinary runlist, so reads returned the encoded bytes as content, writes laid
# plain bytes into a stream the volume expects as an LZNT1 unit, and truncation
# rewrote the layout of units it cannot measure. Read, write and truncate now
# refuse (one capped log line naming the flag), while sparse streams and
# resident values keep working. See scripts/ntfs-compressed-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/ntfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ntfs-compressed-selftest.c \
    fs/ntfs/ntfs_core.c fs/ntfs/lznt1.c fs/ntfs/ntfs_dir.c fs/ntfs/ntfs_format.c \
    -o build/tests/ntfs-compressed-selftest
build/tests/ntfs-compressed-selftest
