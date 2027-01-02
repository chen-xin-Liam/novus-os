#!/usr/bin/env bash
# Host regression for the NVGPU RTX 5070 compatibility runtime.
set -euo pipefail

cd "$(dirname "$0")/.."

HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNVGPU_HOST -Iinclude -O2 -Wall -Wextra -Werror \
    scripts/nvgpu-selftest.c drivers/gpu/drm/nvgpu.c \
    -o build/tests/nvgpu-selftest
build/tests/nvgpu-selftest
