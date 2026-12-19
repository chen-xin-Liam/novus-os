#!/usr/bin/env bash
# Host-side regression test for apps/src/html_color.rs (the CSS colour names
# parsed out of style=""/stylesheets/legacy color=).
#
# The browser used to know 21 names; every other CSS colour name made
# parse_color() return None and the declaration was dropped silently, so a
# crimson heading or a whitesmoke card painted in the body colour.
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
    echo "browser-color-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-color"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-color-selftest.rs \
    -o "$OUT_DIR/browser-color-selftest"
"$OUT_DIR/browser-color-selftest"
