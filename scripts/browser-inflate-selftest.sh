#!/usr/bin/env bash
# Host-side regression test for the browser's deflate/gzip decoder.
#
# The decoder lives in apps/src/inflate.rs and is shared with the browser
# binary, so this compiles that exact file with the host rustc and drives it
# with real zlib output: gzip with and without FNAME, zlib-wrapped and raw
# deflate, stored blocks, and a 1 KiB dynamic-Huffman block that expands to
# 7.9 KiB. Truncated / corrupt streams must be rejected without touching the
# caller's buffer.
set -euo pipefail

cd "$(dirname "$0")/.."

# rustc is not on the msys PATH: the Novus build adds the Windows toolchain
# only inside build_sync.cmd. Look for both spellings.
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
    echo "browser-inflate-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-inflate"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-inflate-selftest.rs \
    -o "$OUT_DIR/browser-inflate-selftest"
"$OUT_DIR/browser-inflate-selftest"
