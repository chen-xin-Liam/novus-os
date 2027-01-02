#!/usr/bin/env bash
# Host-side regression test for the native media player:
#   1. scripts/player-selftest.rs compiles the shared pure-logic module
#      apps/src/player.rs (container probing, PCM decoding, subtitles, speed
#      and volume resampling).
#   2. scripts/player-codec-selftest.c compiles apps/player_codecs.c against
#      the vendored minimp3 and dr_flac headers and checks real MP3/FLAC
#      fixtures (bit-exact/±1 LSB reference output, seek, EOF).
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
    echo "player-selftest: no rustc found" >&2
    exit 2
fi

CC_BIN="${HOSTCC:-}"
if [ -z "$CC_BIN" ]; then
    for cand in gcc /c/msys64/mingw64/bin/gcc; do
        if command -v "$cand" >/dev/null 2>&1; then
            CC_BIN="$cand"
            break
        fi
    done
fi
if [ -z "$CC_BIN" ]; then
    echo "player-selftest: no host C compiler found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-player"
mkdir -p "$OUT_DIR"

"$RUSTC" -O --edition 2021 -A warnings scripts/player-selftest.rs \
    -o "$OUT_DIR/player-selftest"
"$OUT_DIR/player-selftest" scripts/fixtures/player

"$CC_BIN" -O2 -w scripts/player-codec-selftest.c -o "$OUT_DIR/player-codec-selftest"
"$OUT_DIR/player-codec-selftest" scripts/fixtures/player
