#!/usr/bin/env bash
# Host-side regression test for nsh's top-level line scanner
# (apps/src/shell/scan.rs): statement separators (`;`, `&&`, `||`), pipeline
# `|`, the background `&` check and the `$( ... )` bracket matcher that
# parse.rs shares with it.
#
# The rules under test are that a quote run, a backslash escape and a whole
# `$( ... )` substitution are opaque to every cut. The scanner module has no
# dependencies, so this compiles that exact file with the host rustc and
# replays scripts/shell-scan-selftest.rs.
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
    echo "shell-scan-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-shell-scan"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/shell-scan-selftest.rs \
    -o "$OUT_DIR/shell-scan-selftest"
"$OUT_DIR/shell-scan-selftest"