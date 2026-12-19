#!/usr/bin/env bash
# Host-side regression test for reference-relative URL resolution.
#
# The table `browser-url-cases.tsv` is generated from Python's
# urllib.parse.urljoin (RFC 3986 section 5) by `browser-url-oracle.py`, and
# `browser-url-oracle-selftest.rs` runs the browser's own resolver against it.
# This closes the gap the hand-written cases in browser-url-selftest.sh leave:
# they cover the shapes someone remembered, not the cross product of bases
# (with query, with fragment, with authority but no path, with a port) and
# references (dot segments, query-only, fragment-only, absolute paths).
#
# The binary is built outside the tree: the repository is reached through a
# junction whose target contains non-ASCII characters, and the MinGW linker
# that rustc invokes cannot open its own temp object there.
set -euo pipefail

cd "$(dirname "$0")/.."

# A bare `python3` on a Windows host resolves to the Store stub in
# %LOCALAPPDATA%\Microsoft\WindowsApps: it exists on PATH, answers nothing and
# exits 49. Probe by running, and prefer the MSYS interpreter which is known
# to work with the paths this tree uses.
PYTHON="${PYTHON:-}"
if [ -z "$PYTHON" ]; then
    for cand in /c/msys64/usr/bin/python3.exe python3 python; do
        if command -v "$cand" >/dev/null 2>&1 &&
            "$cand" -c 'import sys; sys.exit(0)' >/dev/null 2>&1; then
            PYTHON="$cand"
            break
        fi
    done
fi
if [ -z "$PYTHON" ]; then
    echo "browser-url-oracle-selftest: no working python3 found" >&2
    exit 2
fi

# The table must not drift from urljoin: a case added to the oracle without
# regenerating the table would silently weaken this test.
"$PYTHON" scripts/browser-url-oracle.py --check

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
    echo "browser-url-oracle-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-browser-url-oracle"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/browser-url-oracle-selftest.rs \
    -o "$OUT_DIR/browser-url-oracle-selftest"
"$OUT_DIR/browser-url-oracle-selftest"
