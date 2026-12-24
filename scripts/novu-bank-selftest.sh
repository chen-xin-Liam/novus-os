#!/usr/bin/env bash
# Reclaim of stale update backup banks: see the comment at the top of
# novu-bank-selftest.c. Run from the repository root on any host with a C
# compiler; the stand-in volume lives entirely in memory.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Ifs -Ifs/novusfs -Iinclude -Ikernel -Isecurity/novu \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/novu-bank-selftest.c security/novu/novu_apply.c \
    -o build/tests/novu-bank-selftest
build/tests/novu-bank-selftest
