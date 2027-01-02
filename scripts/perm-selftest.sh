#!/usr/bin/env bash
# Host regression for the unified runtime permission subsystem.
# See scripts/perm-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/perm-selftest.c kernel/perm.c \
    -o build/tests/perm-selftest
build/tests/perm-selftest
