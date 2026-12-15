#!/usr/bin/env bash
# Host-side regression test for the file manager's address bar: click-to-edit
# semantics (select-all, replace, backspace deletes instead of going Up) and
# the path resolution that turns what was typed into an absolute path.
#
# The rules live in apps/src/pathbar.rs and are shared with the file manager,
# so this compiles that exact file with the host rustc.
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
    echo "pathbar-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-pathbar"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/pathbar-selftest.rs \
    -o "$OUT_DIR/pathbar-selftest"
"$OUT_DIR/pathbar-selftest"
