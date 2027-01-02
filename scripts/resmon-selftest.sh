#!/usr/bin/env bash
# Host-side regression test for apps/src/resmon_core.rs
# (resource monitor sampling math, rolling history and chart coordinates).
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
    echo "resmon-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-resmon"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/resmon-selftest.rs \
    -o "$OUT_DIR/resmon-selftest"
"$OUT_DIR/resmon-selftest"
