#!/usr/bin/env bash
# Host regression for the JPEG decoder's scan header (graphics/nd_jpeg.c).
#
# A progressive scan names the band of coefficients it carries in Ss/Se. The
# decoder indexes its zig-zag table and its per-block coefficient slot with
# those two bytes and used to trust them: a file with Se=200 walked 136 bytes
# past the 64-entry table, took the byte it found there as a coefficient
# number, and stored coefficients past the end of a one-block coefficient
# buffer while returning "decoded". The test builds such a frame (and an
# Ss > Se one), asserts both are rejected, and puts a 0xAB tail panel behind
# every allocation the decoder asks for so a stray store is caught rather
# than silently corrupting the heap. Two controls keep the guard honest: a
# legal progressive scan and a baseline frame still have to decode.
# See scripts/jpeg-sos-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/jpeg-sos-selftest.c -o build/tests/jpeg-sos-selftest
build/tests/jpeg-sos-selftest
