#!/usr/bin/env bash
# Host-side regression test for the file manager's failure wording
# (apps/src/fsmsg.rs): "name exists", "read-only volume", "wrong volume" and
# "rename unsupported" must each get their own sentence instead of the single
# "操作失败：名称已存在或文件系统不支持" that covered all four.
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
    echo "fsmsg-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-fsmsg"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/fsmsg-selftest.rs \
    -o "$OUT_DIR/fsmsg-selftest"
"$OUT_DIR/fsmsg-selftest"
