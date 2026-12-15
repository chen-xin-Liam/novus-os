#!/usr/bin/env bash
# Host-side regression test for the browser's refresh-redirect parser.
#
# `Refresh:` / `<meta http-equiv=refresh>` is how PHP pages (and every
# "正在跳转…" stub from Discuz/phpBB) move the user to the next URL while
# answering 200. The parser lives in apps/src/html_redirect.rs and is shared
# with the browser binary, so this compiles that exact file with the host rustc.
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
    echo "browser-refresh-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-refresh"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-refresh-selftest.rs \
    -o "$OUT_DIR/browser-refresh-selftest"
"$OUT_DIR/browser-refresh-selftest"
