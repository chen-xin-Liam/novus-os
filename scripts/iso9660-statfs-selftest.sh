#!/usr/bin/env bash
# Host regression for ISO 9660 volume size: the volume's capacity comes from
# the descriptor the mount used, free space is 0 on closed media, a volume that
# states no size is "unknown", and the VFS statfs hook is actually installed.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/iso9660 -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/iso9660-statfs-selftest.c \
    fs/iso9660/iso9660.c fs/iso9660/vfs_iso9660.c \
    -o build/tests/iso9660-statfs-selftest
build/tests/iso9660-statfs-selftest
