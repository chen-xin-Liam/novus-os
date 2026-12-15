#!/usr/bin/env bash
# Host-side regression test for apps/src/html_list.rs (the `<li>` marker the
# browser puts in front of every list item).
#
# `<ul>` / `<ol>` used to be plain block breaks: a page of bullets rendered as
# a run of ordinary paragraphs, and an ordered list never carried its
# `1. 2. 3.`. This drives the same state machine the browser uses.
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
    echo "browser-list-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-list"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-list-selftest.rs \
    -o "$OUT_DIR/browser-list-selftest"
"$OUT_DIR/browser-list-selftest"
