#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/exfat -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 scripts/exfat-upcase-selftest.c \
    fs/exfat/exfat.c \
    -o build/tests/exfat-upcase-selftest
build/tests/exfat-upcase-selftest

# The same test with the directory scan window cut to four clusters. The 300
# entry directory no longer fits and the boundary lands on a whole entry set,
# so the reader has to refuse it outright instead of listing the part that fits.
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/exfat -Ifs/novusfs \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DEXFAT_SMALL_WINDOW=1 -DEXFAT_DIR_LIMIT=2048u \
    scripts/exfat-upcase-selftest.c fs/exfat/exfat.c \
    -o build/tests/exfat-window-selftest
build/tests/exfat-window-selftest
