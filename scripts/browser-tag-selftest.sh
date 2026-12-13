#!/usr/bin/env bash
# Host-side regression test for apps/src/html_tag.rs.
#
# Three things the browser shows were wrong and are pinned here:
#   * the window title copied `<title>` bytes verbatim, so `A&amp;B` stayed a
#     character reference in the title bar while the body decoded it;
#   * `<img>` and `<input>` were dropped whole, leaving an image page blank and
#     a login page as a line of bare words;
#   * attribute values were read without decoding references.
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
    echo "browser-tag-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-tag"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-tag-selftest.rs \
    -o "$OUT_DIR/browser-tag-selftest"
"$OUT_DIR/browser-tag-selftest"
