#!/usr/bin/env bash
# Host regression test for apps/src/calendar_core.rs: Gregorian/lunar dates,
# named time zones with DST, holiday markers, schedule reminders, alarms and
# TSV persistence.  Compiles the exact module the calendar app uses.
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
    echo "calendar-selftest: no rustc found" >&2
    exit 2
fi

OUT_DIR="${TMPDIR:-/tmp}/novus-calendar"
mkdir -p "$OUT_DIR"
"$RUSTC" -O --edition 2021 scripts/calendar-selftest.rs -o "$OUT_DIR/calendar-selftest"
"$OUT_DIR/calendar-selftest"
