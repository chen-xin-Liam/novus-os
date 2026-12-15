#!/usr/bin/env bash
# Host-side regression test for the file manager's "open with" table and the
# launch slot name that carries a path to the app it picked.
#
# The rules live in apps/src/openwith.rs and are shared with the file manager
# and the viewer, so this compiles that exact file with the host rustc. What it
# guards: a FAT stick lists SETUP.EXE / PHOTO.JPG upper-case, and the old
# code paths tested the lower-case spelling only.
#
# The binary is built outside the tree: the repository is reached through a
# junction whose target contains non-ASCII characters, and the MinGW linker
# that rustc invokes cannot open its own temp object there.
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
    echo "openwith-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-openwith"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/openwith-selftest.rs \
    -o "$OUT_DIR/openwith-selftest"
"$OUT_DIR/openwith-selftest"
