#!/usr/bin/env bash
# Host-side regression test for the unified UI language pack registry.
#
# The Rust applications read apps/src/lang_dict.rs, which tools/langgen/langgen.py
# generates from tools/langgen/strings*.toml and tools/langgen/packs/<code>.toml.
# This compiles that exact generated file with the host rustc and checks the
# fixed pack order, strict UTF-8 sorting, every key resolving to its own text,
# the requested-pack -> en-US -> source fallback chain, locale-code aliases and
# the legacy English lookup. The C side of the same registry is covered by
# lang-dict-selftest.sh.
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
    echo "i18n-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-i18n"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/i18n-selftest.rs -o "$OUT_DIR/i18n-selftest"
"$OUT_DIR/i18n-selftest"
