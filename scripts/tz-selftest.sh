#!/usr/bin/env bash
# Host-side regression test for the shell's time-zone arguments and labels.
#
# The rules live in apps/src/tzfmt.rs and are shared with the shipped `nsh`, so
# this compiles that exact file with the host rustc. What it pins: a whole-hour
# offset from -14 to +14 is accepted in the forms the usage line advertises
# ("UTC+8", "UTC-3", "+5", "8"), anything else is refused, and the label beside
# `date` names the offset the kernel actually applied instead of answering
# "UTC" for everything but +8.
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
    echo "tz-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-tz"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/tz-selftest.rs -o "$OUT_DIR/tz-selftest"
"$OUT_DIR/tz-selftest"
