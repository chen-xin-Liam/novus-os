#!/usr/bin/env bash
# Host regression for the DHCP client (drivers/net/net_dhcp.c).
#
# Three things were wrong, all of them invisible in QEMU because its user-mode
# network broadcasts every reply:
#
#   1. the DISCOVER/REQUEST left the BOOTP BROADCAST flag clear, so a real
#      server was free to unicast the OFFER to an address this stack does not
#      accept yet;
#   2. the option walker consumed a length byte after code 0 (pad), which ate
#      the option that followed a pad;
#   3. the lease was never renewed, so a machine left running past the lease
#      kept using an address the server could hand out again.
#
# The test includes the real file and drives it with a fake link and a fake
# tick counter; see scripts/dhcp-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/dhcp-selftest.c -o build/tests/dhcp-selftest
build/tests/dhcp-selftest
