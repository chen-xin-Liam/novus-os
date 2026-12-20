#!/usr/bin/env bash
# Host-side regression test for apps/src/html_break.rs (line-break
# opportunities used by the browser's greedy wrap).
#
# A run of Chinese with no spaces used to be one "word": when it did not fit,
# it moved to the next line whole, so a list item's `a.` / `9.` marker sat
# alone on its line. Chinese breaks between characters, and this checks that.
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
    echo "browser-break-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-break"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-break-selftest.rs \
    -o "$OUT_DIR/browser-break-selftest"
"$OUT_DIR/browser-break-selftest"
