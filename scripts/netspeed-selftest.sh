#!/usr/bin/env bash
# Host-side regression test for apps/src/netspeed.rs (network speed-test engine,
# HTTP probe builders, TSV history serialisation/compaction and formatting).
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
    echo "netspeed-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-netspeed"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/netspeed-selftest.rs \
    -o "$OUT_DIR/netspeed-selftest"
"$OUT_DIR/netspeed-selftest"
