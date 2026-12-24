#!/usr/bin/env bash
# ext4 "the medium is the authority" test: mounting an image whose superblock
# claims more blocks than the device has must shrink the volume, recount the
# free blocks from the bitmaps, and never hand a block past the end of the
# medium to the write path. Runs entirely in memory with our own formatter, so
# it needs no external tools.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs/ext4 \
    -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ext4-clamp-selftest.c \
    fs/ext4/volume.c fs/ext4/alloc.c fs/ext4/inode.c fs/ext4/dir.c \
    fs/ext4/csum.c fs/ext4/format.c fs/ext4/mount.c \
    -o build/tests/ext4-clamp-selftest
build/tests/ext4-clamp-selftest
