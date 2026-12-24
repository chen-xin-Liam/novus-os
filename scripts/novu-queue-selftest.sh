#!/usr/bin/env bash
# Host regression for the update priority queue (security/novu/novu_queue.c).
#
# novu_queue_add() reported g_count - 1 instead of the slot the entry was
# inserted at, so a package that outranked the queue was announced at the tail.
# The same file showed the queue was never fed at all: novu_service.c now adds
# every package it verifies, which is what gives "defer" and "ignore" an entry
# to act on. See scripts/novu-queue-selftest.c for the assertions; the returned
# slot, the rank order and the dev-channel gate are all checked there.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -Isecurity/novu -O2 -ffreestanding -fno-builtin \
    -Wall -Wextra -Werror -DCONFIG_BIOS_BOOT=0 \
    scripts/novu-queue-selftest.c -o build/tests/novu-queue-selftest
build/tests/novu-queue-selftest