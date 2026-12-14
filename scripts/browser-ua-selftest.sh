#!/usr/bin/env bash
# Host-side regression test for apps/src/html_ua.rs (the emphasis bits an HTML
# tag carries on its own, with no author CSS involved).
#
# The browser has no default style sheet, so <b>, <strong>, <h1>..<h6>, <th>
# and <u> used to render exactly like body text: a heading could not be told
# from the paragraph next to it. This drives the same tag table the browser
# consults in effective_style().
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
    echo "browser-ua-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-ua"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-ua-selftest.rs \
    -o "$OUT_DIR/browser-ua-selftest"
"$OUT_DIR/browser-ua-selftest"