#!/usr/bin/env bash
# Host regression for the Liquid Glass material (graphics/nd_liquid.c) and the
# rounded primitives it is built on (graphics/nd_core.c).
#
# The material is the one part of the desktop a screenshot can only half
# judge: a misplaced blur, a clip bug or a rim that swapped ends all still
# "look like glass". This test compiles the real files over a fake surface and
# asserts the pixel-level properties (contrast collapse, translucency,
# saturation, exact opaque tint, corner/rim geometry, clip honouring, band
# stability). See scripts/nd-liquid-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel \
    -Idrivers/gpu/drm -Igraphics -Iwm/novus-wm -Ifs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 -DCONFIG_NOVUS_DWM=0 \
    scripts/nd-liquid-selftest.c -o build/tests/nd-liquid-selftest
build/tests/nd-liquid-selftest
