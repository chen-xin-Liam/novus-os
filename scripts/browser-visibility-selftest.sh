#!/usr/bin/env bash
# Host-side regression test for `visibility` value parsing.
#
# The rule lives in apps/src/html_css_decl.rs and is shared by the <style> rule
# table and inline style="...". `visibility: hidden` must keep the layout slot
# (unlike display:none) and only stop the glyphs from being painted; unknown
# values must report None so the caller keeps the inherited state.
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
    echo "browser-visibility-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-visibility"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-visibility-selftest.rs \
    -o "$OUT_DIR/browser-visibility-selftest"
"$OUT_DIR/browser-visibility-selftest"
