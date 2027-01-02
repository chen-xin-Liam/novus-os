#!/usr/bin/env bash
# Host regression for IPv4 fragment reassembly in drivers/net/net.c.
#
#   1. net_ip_input() dropped every packet with a nonzero fragment offset and
#      had no reassembly at all, so a datagram split by the path MTU never
#      arrived;
#   2. the first piece was not dropped - its offset is zero - so it went up the
#      stack as a whole datagram whose transport checksum could not match,
#      which made the loss completely silent.
#
# The test includes the real file; see scripts/net-frag-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Isecurity/tls -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/net-frag-selftest.c -o build/tests/net-frag-selftest
build/tests/net-frag-selftest
