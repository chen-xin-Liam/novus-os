#!/usr/bin/env bash
# Host regression for the ISO 9660 / Joliet reader: multi-sector directories,
# a file crossing extents, a device that fails one sector, a damaged record,
# a directory with more names than the node table, Joliet names, and a device
# whose block size is not a power-of-two multiple of 512.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/iso9660 -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/iso9660-selftest.c fs/iso9660/iso9660.c \
    -o build/tests/iso9660-selftest
build/tests/iso9660-selftest
