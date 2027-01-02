#!/usr/bin/env bash
# Host-side regression test for apps/src/archive.rs and its decoders
# (ZIP, tar/tar.gz, 7z LZMA1/LZMA2, RAR4 LZSS, RAR5).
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
    echo "archive-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-archive"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/archive-selftest.rs \
    -o "$OUT_DIR/archive-selftest"
"$OUT_DIR/archive-selftest"
