#!/usr/bin/env bash
# Host regression for the SNTP client (drivers/net/net_ntp.c).
#
# The reply was matched on the sender's address but not its port, so any UDP
# packet from the resolver host could step the system clock. And the request
# was never sent when the local wall clock read zero - the machine with no RTC
# or an unreadable CMOS could never learn the time from the network.
#
# See scripts/net-ntp-selftest.c; it includes the real file so the wire packet
# and the value handed to clock_set_realtime_ns() can both be checked.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 -DCONFIG_NOVUS_NTP=1 \
    scripts/net-ntp-selftest.c -o build/tests/net-ntp-selftest
build/tests/net-ntp-selftest
