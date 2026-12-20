#!/usr/bin/env bash
# Host-side regression test for the shell's path folding
# (apps/src/shell/path.rs::normalize), the one layer every nsh command
# passes its argument through before the syscall.
#
# The case pins the `~` rule: only `~` and `~/...` are the home directory.
# `~name` is another user's home, and this system has no user database, so it
# must stay an ordinary relative component. It used to be expanded as "home
# plus name", which sent `cd ~bob` into /Users/alicebob - a directory the user
# never named, and one that silently wins if it happens to exist.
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
    echo "shell-path-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-shell-path"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/shell-path-selftest.rs \
    -o "$OUT_DIR/shell-path-selftest"
"$OUT_DIR/shell-path-selftest"
