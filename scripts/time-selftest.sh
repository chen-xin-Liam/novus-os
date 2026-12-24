#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build/tests
"${HOSTCC:-cc}" -DNOVUS_HOSTED_BUILD=1 -DCONFIG_NOVUS_NTP=1 -DCONFIG_NOVUS_NET=1 \
  -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs -O2 -Wall -Wextra -Werror \
  -ffunction-sections -fdata-sections -Wl,--gc-sections \
  scripts/time-selftest.c -o build/tests/time-selftest
build/tests/time-selftest
