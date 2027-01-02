#!/usr/bin/env bash
# SMBIOS parser + system information detail page protocol host self test.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -O2 -Wall -Wextra -Werror \
    -Iinclude/uefi -Iinclude -Ikernel \
    scripts/smbios-selftest.c kernel/smbios.c \
    -o build/tests/smbios-selftest
build/tests/smbios-selftest
