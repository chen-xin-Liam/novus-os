#!/usr/bin/env bash
# Host-side regression test for the file manager's clipboard policy:
# Ctrl+C / Ctrl+X / Ctrl+V mapping, and the two "why is this blocked"
# messages (read-only view vs. empty clipboard) that used to be the same
# sentence. The rules live in apps/src/clip.rs and are shared with the
# file manager, so this compiles that exact file with the host rustc.
set -euo pipefail

cd "$(dirname "$0")/.."

RUSTC="${RUSTC:-}"
if [ -z "$RUSTC" ]; then
    for cand in rustc \
        /c/Rust/rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe \
        "$HOME/.rustup/toolchains/stable-x86_64-pc-windows-gnu/bin/rustc.exe"; do
        if command -v "$cand" >/dev/null 2>&1; then
            RUSTC="$cand"
            break
        fi
    done
fi
if [ -z "$RUSTC" ]; then
    echo "clip-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-clip"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/clip-selftest.rs \
    -o "$OUT_DIR/clip-selftest"
"$OUT_DIR/clip-selftest"
