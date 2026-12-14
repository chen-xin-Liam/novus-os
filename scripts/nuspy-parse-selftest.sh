#!/usr/bin/env bash
# Host-side regression test for the nus-python front end (apps/src/py/*.rs).
#
# The lexer classifies `,` `:` `;` `.` as Operator (PUNCTS only holds
# `()[]{}`), while the parser asked for them with match_punct()/expect_punct()
# which only accepted Punctuator. Nothing tested the parser on the host, so
# every comma was silently dropped:
#   * `print(1, 2)` compiled to `print(1)` (second argument vanished);
#   * `[1, 2, 3]` kept one element, `{'a': 1, 'b': 2}` one pair;
#   * every `for` loop was thrown away ("expected 'in'" — `in` is an Operator
#     keyword and the loop target swallowed it as a comparison operator);
#   * `t = (1, 2)` became `t = 1`;
#   * `x = ` (no right-hand side) produced an Assign with a null value and the
#     module still reported success.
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
    echo "nuspy-parse-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-nuspy-parse"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/nuspy-parse-selftest.rs \
    -o "$OUT_DIR/nuspy-parse-selftest"
"$OUT_DIR/nuspy-parse-selftest"