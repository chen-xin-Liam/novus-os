#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs -Ifs/fat \
    -Ifs/ext4 -Ifs/ntfs -Ifs/iso9660 \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/mountcfg-cycle-selftest.c kernel/mountcfg.c \
    kernel/media_event.c \
    fs/vfs_mount.c \
    -o build/tests/mountcfg-cycle-selftest
build/tests/mountcfg-cycle-selftest
