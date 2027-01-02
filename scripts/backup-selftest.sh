#!/usr/bin/env bash
# Host-side regression test for the system backup engine (apps/src/backup.rs):
# full snapshots, selective backups, verification, list and restore, plus
# corruption, truncation, path traversal and failure-cleanup handling.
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
    echo "backup-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-backup"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/backup-selftest.rs \
    -o "$OUT_DIR/backup-selftest"
"$OUT_DIR/backup-selftest"
