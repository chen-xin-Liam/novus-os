#!/usr/bin/env bash
# Host-side regression test for the browser's HTTP response-head framing.
#
# The head parser lives in apps/src/http_head.rs and is shared with the browser
# binary, so this compiles that exact file (plus charset.rs, for the "only the
# head decides the charset" case) with the host rustc and drives it with the
# response shapes real servers send: CRLF heads, bare-LF heads, missing blank
# line, odd status codes, header-name case, whitespace around values, and
# chunked detection that must not be fooled by the word appearing elsewhere.
set -euo pipefail

cd "$(dirname "$0")/.."

# rustc is not on the msys PATH: the Novus build adds the Windows toolchain
# only inside build_sync.cmd. Look for both spellings.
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
    echo "browser-head-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-head"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 -A dead_code scripts/browser-head-selftest.rs \
    -o "$OUT_DIR/browser-head-selftest"
"$OUT_DIR/browser-head-selftest"
