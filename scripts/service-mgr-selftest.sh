#!/usr/bin/env bash
# Build and run the self-hosted service manager selftest on the host.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests out/ci
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 \
    -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs -Ifs/fat \
    -Ifs/ext4 -Ifs/ntfs -Ifs/iso9660 -Idrivers -Idrivers/net \
    -O2 -Wall -Wextra -Werror \
    scripts/service-mgr-selftest.c kernel/service_mgr.c \
    -o build/tests/service-mgr-selftest
build/tests/service-mgr-selftest | tee out/ci/service-mgr-selftest.log
