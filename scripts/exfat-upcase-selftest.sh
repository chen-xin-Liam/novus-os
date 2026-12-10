#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -Iarch/x86_64/include -Ikernel -Ifs -Ifs/exfat -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/exfat-upcase-selftest.c \
    fs/exfat/exfat.c \
    -o build/tests/exfat-upcase-selftest
build/tests/exfat-upcase-selftest
