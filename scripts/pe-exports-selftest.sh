#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/pe-exports-selftest.c kernel/pe_exports.c \
    -o build/tests/pe-exports-selftest
build/tests/pe-exports-selftest
