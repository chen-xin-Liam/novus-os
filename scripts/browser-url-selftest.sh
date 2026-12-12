#!/usr/bin/env bash
# Host-side regression test for the browser's URL splitting and resolution.
#
# The rules live in apps/src/url.rs and are shared with the browser binary, so
# this compiles that exact file with the host rustc. The cases that matter are
# the base addresses that already carry a query or a fragment: resolving a
# relative link against "http://host?q=1" used to produce
# "http://host?q=1/page.html", which split_url() reads as host "host" and the
# request target "?q=1/page.html" - a request line no server accepts.
#
# The binary is built outside the tree: the repository is reached through a
# junction whose target contains non-ASCII characters, and the MinGW linker
# that rustc invokes cannot open its own temp object there.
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
    echo "browser-url-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-url"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-url-selftest.rs \
    -o "$OUT_DIR/browser-url-selftest"
"$OUT_DIR/browser-url-selftest"
