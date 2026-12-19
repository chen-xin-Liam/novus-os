#!/usr/bin/env bash
# Host-side regression test for `text-decoration` value parsing.
#
# The rules live in apps/src/html_css_decl.rs and are shared with the browser
# binary (both the <style> rule table and inline style="..."). Before this the
# parser only knew the two positive words, so `text-decoration: none` did
# nothing and a link's underline (or <u>'s) could never be taken away.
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
    echo "browser-decoration-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-decoration"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-decoration-selftest.rs \
    -o "$OUT_DIR/browser-decoration-selftest"
"$OUT_DIR/browser-decoration-selftest"
