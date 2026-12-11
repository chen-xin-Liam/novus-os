#!/usr/bin/env bash
# Host-side regression test for the browser's chunked-body decoder.
#
# The decoder lives in apps/src/http_chunk.rs and is shared with the browser
# binary, so this compiles that exact file with the host rustc and drives it
# with real Transfer-Encoding: chunked wire shapes. Chunk extensions, the
# offset of the body inside the response buffer and a truncated body are all
# covered; HEAD's decoder loses the first data byte of every chunk.
#
# The binary is built outside the tree: the repository is reached through a
# junction whose target contains non-ASCII characters, and the MinGW linker
# that rustc invokes cannot open its own temp object there ("ld: cannot find
# ...\rustcXXXX\symbols.o"). A C compiler in msys is unaffected, which is why
# the other selftests can still write into build/tests.
set -euo pipefail

cd "$(dirname "$0")/.."

# rustc is not on the msys PATH: the Novus build adds the Windows toolchain
# only inside build_sync.cmd. Look for both spellings.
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
    echo "browser-chunk-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-chunk"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-chunk-selftest.rs \
    -o "$OUT_DIR/browser-chunk-selftest"
"$OUT_DIR/browser-chunk-selftest"
