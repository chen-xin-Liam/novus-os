#!/usr/bin/env bash
# Host-side end-to-end test for nsh (apps/src/shell) on top of the real
# userspace sources: fs.rs, ipc.rs, sinfo.rs, tzfmt.rs, novusd_proto.rs and the
# whole shell module are compiled for the host with a small in-memory VFS that
# answers the raw syscall numbers fs.rs issues. Every assertion runs real
# shell lines through Shell::run_line and checks stdout + exit status.
#
# The Rust source has `#[path]` root attributes, so it is compiled directly by
# rustc without cargo. The binary is built outside the tree: the repository is
# reached through a junction whose target contains non-ASCII characters, and
# the MinGW linker that rustc invokes cannot open its own temp object there.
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
    echo "shell-exec-selftest: no rustc found" >&2
    exit 2
fi

# Compile-time strings the app normally receives from apps/build.rs.
NOVUS_VERSION="$(sed -n 's/^NOVUS_VERSION=//p' VERSION | head -n1)"
NOVUS_VERSION_NAME="$(sed -n 's/^NOVUS_VERSION_NAME=//p' VERSION | head -n1)"
export NOVUS_VERSION NOVUS_VERSION_NAME
export NOVU_RELEASE_PUBKEY=""

OUT_DIR="${TMPDIR:-/tmp}/novus-shell-exec"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 -A warnings scripts/shell-exec-selftest.rs \
    -o "$OUT_DIR/shell-exec-selftest"
"$OUT_DIR/shell-exec-selftest"