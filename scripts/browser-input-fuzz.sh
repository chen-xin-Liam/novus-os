#!/usr/bin/env bash
# Host-side fuzz pass over the browser's network-facing parsers that the first
# fuzz entry (scripts/browser-parser-fuzz.rs) does not reach: cookies, HTTP
# response framing, chunked bodies, list markers, refresh redirects, CSS
# colours/rules, URLs, timezone arguments and the open-with table.
#
# The modules under test are the same files the browser is built from, and the
# only thing being asserted is that none of them panics on hostile bytes: the
# browser is a separate process, so a slicing panic there is a vanished window
# instead of an error page.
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
    echo "browser-input-fuzz: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-input-fuzz"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-input-fuzz.rs \
    -o "$OUT_DIR/browser-input-fuzz" 2>"$OUT_DIR/build.log" || {
    cat "$OUT_DIR/build.log" >&2
    exit 2
}
# The deterministic seed means a failure is reproducible: the harness prints the
# exact input behind it.
FUZZ_ROUNDS="${FUZZ_ROUNDS:-3000}" "$OUT_DIR/browser-input-fuzz"
