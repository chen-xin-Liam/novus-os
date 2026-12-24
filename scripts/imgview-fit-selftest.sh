#!/usr/bin/env bash
# Host regression for the JPEG viewer's frame budget (apps/imgview_jpeg.c).
#
# The viewer decodes into a fixed 2 MiB scratch bank and draws into a
# 512x320 pixel buffer. This suite compiles the shipped glue plus the real
# graphics/nd_jpeg.c and runs four real encoder outputs through it: a
# 4032x3024 landscape photo, the same picture in portrait, a small image
# that already fits, and a 5 MB frame with real detail (a phone-sized file
# the old 512 KiB input bank refused). It pins the window geometry, the
# aspect ratio, the colour layout after downsampling, the input size the
# app has to accept, and - as a checked fact rather than a comment - that
# the previous "1/8 or refuse" decision rejects the 12 MP photo.
# See scripts/imgview-fit-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/imgview-fit-selftest.c -o build/tests/imgview-fit-selftest
build/tests/imgview-fit-selftest \
    scripts/data/imgview-12mp.jpg \
    scripts/data/imgview-port.jpg \
    scripts/data/imgview-small.jpg \
    scripts/data/imgview-photo.jpg
