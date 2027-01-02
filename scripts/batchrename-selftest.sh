#!/usr/bin/env bash
# Host-side regression test for apps/src/batchrename.rs: sequence templates,
# literal find/replace and the small regular-expression engine (captures,
# alternation, classes, bounded/lazy quantifiers, anchors and UTF-8 names).
set -euo pipefail

cd "$(dirname "$0")/.."

RUSTC="${RUSTC:-}"
if [ -z "$RUSTC" ]; then
    for cand in rustc \
        /c/Rust/rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe \
        "$HOME/.rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe"; do
        if command -v "$cand" >/dev/null 2>&1; then
            RUSTC="$cand"
            break
        fi
    done
fi
if [ -z "$RUSTC" ]; then
    echo "batchrename-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-batchrename"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/batchrename-selftest.rs \
    -o "$OUT_DIR/batchrename-selftest"
"$OUT_DIR/batchrename-selftest"
