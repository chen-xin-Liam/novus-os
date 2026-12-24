#!/usr/bin/env bash
# Host regression for the A-record resolver (drivers/net/net_dns.c).
#
# The query buffer was sized for a 144-byte name while RFC 1035 allows 255, and
# the room reserved for QTYPE/QCLASS was two bytes short: a name that filled
# the old buffer put those writes past the end of the array. The answer parser
# also walked reserved label types as if they were lengths, and reported a
# truncated (TC) response as "no A record".
#
# See scripts/dns-selftest.c; it includes the real file so the static query
# buffer can be checked from the outside.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/dns-selftest.c -o build/tests/dns-selftest
build/tests/dns-selftest
