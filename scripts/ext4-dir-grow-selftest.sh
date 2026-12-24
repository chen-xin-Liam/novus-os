#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs/ext4 \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/ext4-dir-grow-selftest.c fs/ext4/dir.c fs/ext4/csum.c \
    -o build/tests/ext4-dir-grow-selftest
build/tests/ext4-dir-grow-selftest
