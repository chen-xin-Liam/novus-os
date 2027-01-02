#!/usr/bin/env bash
# Host regression for the ARP cache in drivers/net/net.c.
#
# Three things were wrong there, and only one of them was visible on the wire
# from this side:
#
#   1. no ARP request was ever answered, so no peer could reach this machine
#      first (inbound ping, inbound TCP, a server running here) - the peer's
#      ARP stayed unanswered while outbound traffic, which resolves the peer
#      itself, worked fine;
#   2. a lookup refreshed the entry's age, so a mapping used more often than
#      once per 30 s never expired and a changed MAC behind an address was
#      never re-resolved;
#   3. any reply on the LAN was cached, whoever it was addressed to, and a
#      request never taught anything; a full table also dropped slot 0 no
#      matter how fresh it was.
#
# The test includes the real file and drives it through a fake device; see
# scripts/arp-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Isecurity/tls -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/arp-selftest.c -o build/tests/arp-selftest
build/tests/arp-selftest
