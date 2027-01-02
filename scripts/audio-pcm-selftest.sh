#!/usr/bin/env bash
# Host regression for drivers/audio/audio_pcm.c: WAV header, peak/level,
# deterministic simulated microphone PCM and cyclic DMA copy.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Idrivers/audio \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    scripts/audio-pcm-selftest.c drivers/audio/audio_pcm.c \
    -o build/tests/audio-pcm-selftest
build/tests/audio-pcm-selftest
