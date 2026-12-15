#!/usr/bin/env bash
# Host-side regression test for apps/src/html_rule.rs (the `<hr>` marker in the
# body text stream).
#
# The browser has no draw-command stream: strip_html flattens the page to text
# and wrap cuts it into lines. `<hr>` therefore survives as a line that holds
# only a control byte; draw turns that line into a 1 px rule. This drives the
# same predicate wrap consults, so a rule line cannot silently become a blank
# line again, and a line of real text cannot be swallowed by one.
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
    echo "browser-rule-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-rule"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-rule-selftest.rs \
    -o "$OUT_DIR/browser-rule-selftest"
"$OUT_DIR/browser-rule-selftest"