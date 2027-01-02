#!/usr/bin/env bash
# Host-side test for the shared USB class recogniser in include/novus/usb_class.h.
set -euo pipefail

cd "$(dirname "$0")/.."

CC="${CC:-}"
if [ -z "$CC" ]; then
    for cand in gcc cc /c/msys64/mingw64/bin/gcc.exe x86_64-w64-mingw32-gcc; do
        if command -v "$cand" >/dev/null 2>&1; then
            CC="$cand"
            break
        fi
    done
fi
if [ -z "$CC" ]; then
    echo "usb-class-selftest: no C compiler found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-usb-class"
mkdir -p "$OUT_DIR"
"$CC" -Iarch/x86_64/include -Iinclude -O2 -Wall -Wextra \
    -Wno-unused-function \
    scripts/usb-class-selftest.c -o "$OUT_DIR/usb-class-selftest"
"$OUT_DIR/usb-class-selftest"
