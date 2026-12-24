#!/usr/bin/env bash
# Host regression for the generated pinyin table (graphics/nd_ime_dict.c).
#
# Two things are checked here and nothing else in the tree checks either:
#
#   1. the committed table is exactly what tools/imegen/imegen.py produces from
#      tools/imegen/pinyin.txt (`--check`); the generator used to drop two
#      hand-written comment blocks on every run, so `--gen` was not idempotent
#      and nobody noticed because nothing compared the two;
#   2. the invariants graphics/nd_ime.c relies on hold in the generated file:
#      sorted syllables, pool offsets that point at syllable i, contiguous
#      candidate runs, 1..6 candidates per syllable, and every prefix of every
#      syllable accepted by the same binary search the IME uses to decide
#      whether a keystroke may extend the composition buffer.
set -euo pipefail
cd "$(dirname "$0")/.."

PY="${PYTHON:-python3}"
if command -v "$PY" >/dev/null 2>&1; then
    "$PY" tools/imegen/imegen.py --check
else
    echo "ime-dict-selftest: no $PY, skipping the generator cross-check"
fi

HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_DWM=0 \
    scripts/ime-dict-selftest.c \
    -o build/tests/ime-dict-selftest
build/tests/ime-dict-selftest
