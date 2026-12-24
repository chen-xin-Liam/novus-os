#!/usr/bin/env bash
# ext4 durability: sync() has to reach the medium, not just the drive's
# write-back cache. See scripts/ext4-durable-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/ext4 \
    -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ext4-durable-selftest.c \
    fs/ext4/volume.c fs/ext4/alloc.c fs/ext4/inode.c fs/ext4/dir.c \
    fs/ext4/csum.c fs/ext4/format.c fs/ext4/mount.c \
    -o build/tests/ext4-durable-selftest
build/tests/ext4-durable-selftest