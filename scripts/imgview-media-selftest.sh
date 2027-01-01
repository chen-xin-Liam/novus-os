#!/usr/bin/env bash
# Host regression for the media-player expansion: PNG/BMP/PNM/TGA/QOI/ICO
# still decoding, GIF frame stepping with delays, and MJPEG/AVI scanning.
# See scripts/imgview-media-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/imgview-media-selftest.c -o build/tests/imgview-media-selftest
build/tests/imgview-media-selftest scripts/data/imgview-anim.gif \
    scripts/data/imgview-small.jpg scripts/data/imgview-static.gif
