#!/usr/bin/env bash
# Host regression for GIF support in the image viewer (apps/imgview_gif.c).
#
# The file manager used to answer a .gif double-click with "no application
# for this file"; the viewer now sniffs GIF87a/GIF89a and composites frames
# into the window-sized canvas. This suite builds GIF streams byte by byte
# (including an LZW encoder) and checks exact pixels: static frames,
# transparency over an earlier frame, disposal 2 and 3, interlacing, local
# colour tables, a GIF larger than the window, malformed streams, the
# committed fixtures and a JPEG through the same entry point.
# See scripts/imgview-gif-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/imgview-gif-selftest.c -o build/tests/imgview-gif-selftest
build/tests/imgview-gif-selftest scripts/data/imgview-anim.gif \
    scripts/data/imgview-static.gif scripts/data/imgview-small.jpg
