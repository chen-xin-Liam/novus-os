#!/usr/bin/env bash
# Host-side regression test for the file manager's details list: what one
# wheel notch does to the view (three rows, clamped to the last screen) and
# where the selected row ends up after the wheel scrolled away from it.
#
# The rules live in apps/src/listview.rs and are shared with the file manager,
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
    echo "listview-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-listview"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/listview-selftest.rs \
    -o "$OUT_DIR/listview-selftest"
"$OUT_DIR/listview-selftest"
