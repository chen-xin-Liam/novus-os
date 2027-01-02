#!/usr/bin/env bash
# Host regression for the ARP / routing-table diagnostics and route cache
# refresh in drivers/net/net.c and the sysinfo 0x0339/0x033A wire layout.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Isecurity/tls -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/netdiag-selftest.c -o build/tests/netdiag-selftest
build/tests/netdiag-selftest
