#!/usr/bin/env bash
# Host-side regression test for apps/src/html_css_color.rs — the single parser
# behind every `color:` / `background-color:` declaration.
#
# It pins the four syntaxes the browser accepts (#hex with 3/4/6/8 digits,
# rgb()/rgba(), hsl()/hsla(), names) and the inputs that must stay refused.
# A colour value the browser cannot parse is dropped silently, so a wrong answer
# here shows up on the page as "my CSS did nothing".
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
    echo "browser-css-color-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-css-color"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-css-color-selftest.rs \
    -o "$OUT_DIR/browser-css-color-selftest"
"$OUT_DIR/browser-css-color-selftest"
