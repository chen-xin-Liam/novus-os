#!/usr/bin/env bash
# Host regression for the read-only / missing-operation gates in fs/vfs.c:
# a read-only volume (FAT/ISO/exFAT, or a root mounted `ro`) must refuse
# write/unlink/rename without entering the back end, a writable one must not,
# and a back end with a NULL operation must not be called through it.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/vfs-readonly-selftest.c fs/vfs.c \
    scripts/vfs-backend-shim.c -o build/tests/vfs-readonly-selftest
build/tests/vfs-readonly-selftest
