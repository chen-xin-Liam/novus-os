#!/usr/bin/env bash
# Host-side regression test for the native PDF viewer's parser
# (apps/src/pdf.rs): classic xref, xref streams + object streams + PNG
# predictor, broken-startxref recovery, incremental updates, outlines /
# named destinations, ToUnicode, vector paths, images and form XObjects.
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
    echo "pdf-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-pdf"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/pdf-selftest.rs \
    -o "$OUT_DIR/pdf-selftest"
"$OUT_DIR/pdf-selftest"
