#!/usr/bin/env bash
# Host regression for exFAT free-space reporting: the adapter answers SYS_STATFS
# from the allocation bitmap (root entry 0x81), maps bit N to cluster N+2, does
# not count padding bits past cluster_count, and answers "unknown" instead of
# "0 free" when the bitmap is missing, short or unreadable.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/exfat \
    -Ifs/novusfs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/exfat-statfs-selftest.c \
    fs/exfat/exfat.c -o build/tests/exfat-statfs-selftest
build/tests/exfat-statfs-selftest
