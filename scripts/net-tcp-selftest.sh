#!/usr/bin/env bash
# Host regression for the minimal TCP client (drivers/net/net_tcp.c).
#
# net_tcp_input() used to trust every segment the link handed it: the TCP
# checksum was never verified, so a damaged payload was buffered and ACKed, and
# a segment that did not fit the receive buffer still advanced the receive edge
# by its full length, so the bytes that were dropped were never resent.
#
# The test includes the real file and drives it with a fake link; see
# scripts/net-tcp-selftest.c for the two failures and the independent checksum
# implementation used to build the segments.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/net-tcp-selftest.c -o build/tests/net-tcp-selftest
build/tests/net-tcp-selftest
