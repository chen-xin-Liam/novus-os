#!/usr/bin/env bash
# Host-side regression test for CSS custom properties and var() expansion.
set -euo pipefail

cd "$(dirname "$0")/.."

RUSTC="${RUSTC:-}"
if [ -z "$RUSTC" ]; then
    for cand in rustc \
        /c/Rust/rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe; do
        if command -v "$cand" >/dev/null 2>&1; then
            RUSTC="$cand"
            break
        fi
    done
fi
if [ -z "$RUSTC" ]; then
    echo "browser-css-var-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-css-var"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-css-var-selftest.rs \
    -o "$OUT_DIR/browser-css-var-selftest"
"$OUT_DIR/browser-css-var-selftest"
