#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNCGL_HOST -Iinclude -O2 -Wall -Wextra -Werror \
    scripts/ncgl-selftest.c drivers/gpu/drm/ncgl.c \
    -o build/tests/ncgl-selftest
build/tests/ncgl-selftest
