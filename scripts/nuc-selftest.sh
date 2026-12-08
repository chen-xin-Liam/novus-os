#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -Iarch/x86_64/include -Ikernel \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/nuc-selftest.c kernel/nuc.c \
    scripts/nuc-prog-shim.c \
    -o build/tests/nuc-selftest
build/tests/nuc-selftest
