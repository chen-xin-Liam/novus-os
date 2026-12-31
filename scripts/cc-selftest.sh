#!/bin/sh
# Build and run the host-side self-test for the in-OS C compiler engine.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUT=${TMPDIR:-/tmp}/novus-cc-selftest.$$
trap 'rm -f "$OUT"' EXIT
rustc --edition 2021 -O "$ROOT/scripts/cc-selftest.rs" -o "$OUT"
"$OUT"
