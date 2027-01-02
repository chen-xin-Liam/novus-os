#!/usr/bin/env bash
# Multi-monitor topology/mode/layout host self test.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -O2 -Wall -Wextra -Werror \
    -Iarch/x86_64/include -Iinclude \
    scripts/multimon-selftest.c graphics/nd_multimon.c \
    -o build/tests/multimon-selftest
build/tests/multimon-selftest
