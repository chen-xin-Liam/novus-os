#!/usr/bin/env bash
# Host-side regression test for CSS class-name matching.
#
# `class` holds a whitespace-separated LIST of names, so `.btn` must match an
# element carrying `class="btn btn-primary"`. The old code compared the whole
# attribute string against the single selector name, so any element with two or
# more classes matched nothing at all.
#
# The rule lives in apps/src/html_css_decl.rs::class_has().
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
    echo "browser-class-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-class"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-class-selftest.rs \
    -o "$OUT_DIR/browser-class-selftest"
"$OUT_DIR/browser-class-selftest"
