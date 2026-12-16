#!/usr/bin/env bash
# Build and run the service ABI validator selftest on the host.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests out/ci
"$HOSTCC" -DNOVUS_HOST_SELFTEST=1 -idirafter kernel \
    -O2 -Wall -Wextra -Werror -pthread \
    scripts/svc-abi-selftest.c -o build/tests/svc-abi-selftest
build/tests/svc-abi-selftest | tee out/ci/svc-abi-selftest.log
