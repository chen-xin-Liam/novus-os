#!/usr/bin/env bash
# Host-side regression test for apps/src/html_align.rs (text-align / align= /
# <center>).
#
# The browser has no block boxes: a line's left edge is decided by draw. The
# alignment lives on the per-byte style (inherited through the open-element
# stack), wrap copies it onto each line, and draw turns it into a pixel offset.
# This drives the same value table and the same pixel arithmetic, so
# "text-align: center" cannot silently go back to flush left, and an unknown
# value cannot swallow an enclosing center.
set -euo pipefail

cd "$(dirname "$0")/.."

RUSTC="${RUSTC:-}"
if [ -z "$RUSTC" ]; then
    for cand in rustc \
        /c/Rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe \
        /c/Rust/rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe; do
        if command -v "$cand" >/dev/null 2>&1; then
            RUSTC="$cand"
            break
        fi
    done
fi
if [ -z "$RUSTC" ]; then
    echo "browser-align-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-align"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-align-selftest.rs \
    -o "$OUT_DIR/browser-align-selftest"
"$OUT_DIR/browser-align-selftest"