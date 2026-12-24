#!/usr/bin/env bash
# Host-side regression test for drivers/usb/xhci/xhci_fields.h.
#
# The three decoders in that header are the ones the xHCI driver used to
# hard-code: how many scratchpad pages the controller asks for, where the Nth
# context starts inside the input context, and what an interrupt endpoint's
# Interval field has to say for a given bInterval. A wrong shift or a stride
# that ignores CSZ compiles fine and then only shows up on metal, so the same
# arithmetic is pinned here against the host compiler.
#
# The header is plain integer math (no kernel headers, no inline asm), which is
# what makes this possible without a cross toolchain.
set -euo pipefail

cd "$(dirname "$0")/.."

CC="${CC:-}"
if [ -z "$CC" ]; then
    for cand in gcc cc /c/msys64/mingw64/bin/gcc.exe \
        x86_64-w64-mingw32-gcc; do
        if command -v "$cand" >/dev/null 2>&1; then
            CC="$cand"
            break
        fi
    done
fi
if [ -z "$CC" ]; then
    echo "xhci-fields-selftest: no C compiler found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-xhci-fields"
mkdir -p "$OUT_DIR"
"$CC" -O2 -I drivers/usb/xhci scripts/xhci-fields-selftest.c -o "$OUT_DIR/xhci-fields-selftest"
"$OUT_DIR/xhci-fields-selftest"