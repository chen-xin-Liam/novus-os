#!/usr/bin/env bash
# Host-side regression test for the recorder's pure Rust helpers
# (apps/src/audio.rs): WAV header, peak/level, waveform bins, time format.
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
    echo "audio-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-audio"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/audio-selftest.rs \
    -o "$OUT_DIR/audio-selftest"
"$OUT_DIR/audio-selftest"
