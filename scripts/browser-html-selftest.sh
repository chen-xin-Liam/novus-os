#!/usr/bin/env bash
# Host-side regression test for the browser's HTML character-reference table.
#
# The table lives in apps/src/html_entity.rs and is shared with the browser
# binary. HEAD only knew nine names, so `&copy;` / `&middot;` / `&times;` were
# printed as literal text; this drives the same bytes a real page carries.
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
    echo "browser-html-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-html"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-html-selftest.rs \
    -o "$OUT_DIR/browser-html-selftest"
"$OUT_DIR/browser-html-selftest"
