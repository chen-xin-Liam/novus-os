#!/usr/bin/env bash
# Host regression for the UDP receive and send checks in drivers/net/net.c.
#
#   1. net_udp_input() never verified the UDP checksum, so a flipped bit or a
#      planted datagram reached the DHCP/DNS/NTP parsers intact - UDP was the
#      only receive path in the stack without its own check;
#   2. the UDP length field was ignored in both directions, so Ethernet padding
#      behind a short datagram was handed to a parser as payload and a lying
#      length was never noticed;
#   3. net_udp_send() transmitted a zero checksum ("not computed"), which left
#      every datagram we send unverifiable on the wire.
#
# The test includes the real file; see scripts/udp-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Isecurity/tls -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/udp-selftest.c -o build/tests/udp-selftest
build/tests/udp-selftest
