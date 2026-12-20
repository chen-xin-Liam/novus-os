#!/usr/bin/env bash
# Host-side regression test for the "does this selector fit the rule table" gate.
#
# `parse_css()` used to reject every selector of 32 bytes or more while
# `CssRule.sel` was already 128 bytes wide, so those rules were dropped in
# silence and the page rendered unstyled. The policy now lives in
# apps/src/html_css_decl.rs::sel_fits() and is shared with the rule table width.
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
    echo "browser-css-sel-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-css-sel"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-css-sel-selftest.rs \
    -o "$OUT_DIR/browser-css-sel-selftest"
"$OUT_DIR/browser-css-sel-selftest"
