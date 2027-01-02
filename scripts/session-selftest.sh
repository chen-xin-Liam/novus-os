#!/usr/bin/env bash
# Session management (lock, unlock, user switch, logout, v2 accounts) host test.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests out/ci
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -O2 -Wall -Wextra -Werror \
    -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs -Ifs/fat \
    -Ifs/ext4 -Ifs/ntfs -Ifs/iso9660 -Idrivers -Idrivers/net \
    scripts/session-selftest.c kernel/session.c \
    -o build/tests/session-selftest
build/tests/session-selftest | tee out/ci/session-selftest.log
