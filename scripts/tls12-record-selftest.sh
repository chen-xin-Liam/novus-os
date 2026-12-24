#!/usr/bin/env bash
# Host regression for TLS record framing (see tls12-record-selftest.c).
#
# rec_write() must push the record header and the body as one byte run, because
# the stack turns every io.send() into its own TCP segment. The test links the
# real tls12_client.c against stub ciphers and a fake transport that counts
# sends, so a regression back to "header first, body next" fails here instead of
# only showing up as a split ClientHello in a pcap.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_NET=1 \
    scripts/tls12-record-selftest.c -o build/tests/tls12-record-selftest
exec build/tests/tls12-record-selftest
