#!/usr/bin/env bash
# Host-side regression test for CSS declaration splitting and `display: none`.
#
# The rules live in apps/src/html_css_decl.rs and are shared with the browser
# binary (both the <style> rule table and inline style="..."). Before this the
# browser did not know `display` at all, so `display:none` blocks - nav menus,
# dialogs, the mobile copy of the body - were painted as ordinary paragraphs.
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
    echo "browser-display-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-display"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-display-selftest.rs \
    -o "$OUT_DIR/browser-display-selftest"
"$OUT_DIR/browser-display-selftest"
