#!/usr/bin/env bash
# Host-side regression test for the browser's cookie jar.
#
# The jar lives in apps/src/cookie.rs and is shared with the browser binary,
# so this compiles that exact file with the host rustc and drives it with the
# Set-Cookie shapes a PHP (or any session) page sends: attributes after the
# value, refreshes of the same name, an empty value meaning delete, a full
# jar, and an output buffer too small to hold the next entry.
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
    echo "browser-cookie-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-cookie"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-cookie-selftest.rs \
    -o "$OUT_DIR/browser-cookie-selftest"
"$OUT_DIR/browser-cookie-selftest"
