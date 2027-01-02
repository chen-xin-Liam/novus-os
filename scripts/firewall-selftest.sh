#!/usr/bin/env bash
# Firewall rule engine / simple block config / listening view host self test.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -O2 -ffreestanding -fno-builtin \
    -Wall -Wextra -Werror \
    -Iarch/x86_64/include -Iinclude -Ikernel -Ifs -Ifs/novusfs -Idrivers/net \
    -Isecurity/tls \
    scripts/firewall-selftest.c drivers/net/net_firewall.c \
    -o build/tests/firewall-selftest
build/tests/firewall-selftest
