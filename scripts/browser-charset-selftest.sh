#!/usr/bin/env bash
# Host-side regression test for the browser's GB2312/GBK body decoder.
#
# Chinese PHP sites (Discuz, phpBB, `header('Content-Type: text/html;
# charset=gb2312')`) still answer in GB2312/GBK. Those bytes are not UTF-8, so
# before apps/src/charset.rs existed the whole body vanished from the window.
# This compiles that exact file (and the generated table) with the host rustc.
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
    echo "browser-charset-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-charset"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-charset-selftest.rs \
    -o "$OUT_DIR/browser-charset-selftest"
"$OUT_DIR/browser-charset-selftest"
