#!/usr/bin/env bash
# Host regression for the LZNT1 decoder (fs/ntfs/lznt1.c).
#
# LZNT1 is how NTFS stores a compressed $DATA stream. The driver used to hand
# such a file back byte for byte as it sat on the medium (garbage), then refused
# it (honest, but every compressed file unreachable), and now decodes it. This
# case drives the decoder with hand-built streams: raw chunks, literal chunks,
# back-references, the phrase that fills a whole 4 KiB chunk, cluster padding,
# and the malformed shapes that must be refused rather than half-delivered.
# See scripts/lznt1-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Ikernel -Ifs -Ifs/ntfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/lznt1-selftest.c fs/ntfs/lznt1.c \
    -o build/tests/lznt1-selftest
build/tests/lznt1-selftest
