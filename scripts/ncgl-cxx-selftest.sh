#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
if [ -n "${HOSTCXX:-}" ]; then
    CXX="$HOSTCXX"
else
    CXX=""
    for cand in g++ c++ clang++; do
        if command -v "$cand" >/dev/null 2>&1; then CXX="$cand"; break; fi
    done
fi
if [ -z "$CXX" ]; then
    echo "ncgl-cxx-selftest: no C++ host compiler found" >&2
    exit 2
fi
mkdir -p build/tests
"$HOSTCC" -DNCGL_HOST -Iinclude -O2 -Wall -Wextra -Werror \
    -c drivers/gpu/drm/ncgl.c -o build/tests/ncgl-host.o
"$CXX" -DNCGL_HOST -std=c++17 -Iinclude -O2 -Wall -Wextra -Werror \
    scripts/ncgl-cxx-selftest.cpp build/tests/ncgl-host.o \
    -o build/tests/ncgl-cxx-selftest
build/tests/ncgl-cxx-selftest
