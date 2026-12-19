#!/usr/bin/env bash
# Host-side regression test for the shell's glob matcher.
#
# The rules live in apps/src/shell/path.rs and are shared by `ls`/`cp`/`rm`
# expansion and by `find -name`, so this compiles that exact file with the host
# rustc and replays scripts/shell-glob-cases.tsv. The expected column of that
# table is produced by Python's fnmatch (scripts/shell-glob-oracle.py), which is
# an independent implementation of the same POSIX-matching rules.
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
    echo "shell-glob-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-shell-glob"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/shell-glob-selftest.rs \
    -o "$OUT_DIR/shell-glob-selftest"
"$OUT_DIR/shell-glob-selftest"
