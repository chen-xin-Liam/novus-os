#!/usr/bin/env bash
# Host regression for EXIF orientation in the JPEG viewer.
#
# Phone cameras store a portrait shot landscape and say how to turn it in
# APP1/Exif tag 0x0112. The viewer ignored the tag and showed the frame on
# its side. This suite exercises the parser against hand-built streams
# (both byte orders, the tag behind another entry, wrong field type, count
# 0, orientation 0/9, bad magic, bad IFD offset, an XMP APP1 in front, two
# Exif blocks, a truncated segment, garbage, fill bytes, no Exif at all),
# the geometry against the Exif table's own "0th row/column is <side>"
# statement plus an independently written reference transform, and decodes
# scripts/data/imgview-exif6.jpg end to end - red band on top of an upright
# portrait - with the same bytes minus the tag as the negative control.
# See scripts/imgview-orient-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/imgview-orient-selftest.c -o build/tests/imgview-orient-selftest
build/tests/imgview-orient-selftest scripts/data/imgview-exif6.jpg
