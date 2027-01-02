#!/usr/bin/env bash
# Host-side regression test for the software package dependency resolver.
#
# The logic lives in apps/src/pkgdep.rs and is shared with nsh's novus-pkg
# builtin, so this compiles that exact file with the host rustc. What it pins:
# version ordering / constraints / dependency expressions, NUP manifest and
# repository index parsing, transitive dependency ordering, keeping installed
# versions while upgrading only when a constraint requires it, --pin handling,
# conflict reports (all competing requirements, installed and available
# versions) plus executable suggestions, backtracking to an older candidate,
# missing packages, dependency cycles and never silently downgrading an
# installed package.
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
    echo "pkgdep-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-pkgdep"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 -A warnings scripts/pkgdep-selftest.rs -o "$OUT_DIR/pkgdep-selftest"
"$OUT_DIR/pkgdep-selftest"
