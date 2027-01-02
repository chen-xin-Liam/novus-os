#!/usr/bin/env bash
# Host-side regression test for apps/src/explorer.rs: navigation tree rows,
# folder highlighting, and large-icon grid geometry used by the file manager.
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
    echo "explorer-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-explorer"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/explorer-selftest.rs \
    -o "$OUT_DIR/explorer-selftest"
"$OUT_DIR/explorer-selftest"
