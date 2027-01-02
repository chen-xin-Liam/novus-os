#!/usr/bin/env bash
# Host regression for the user crash capture / signal fault delivery feature
# (batch 711). Links kernel/signal.c and kernel/crash.c with scheduler,
# user copy, work queue and klog stubbed out; see scripts/crash-selftest.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -Ifs/novusfs -Isecurity/nkm -Isecurity/novu \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_SCHED=1 \
    scripts/crash-selftest.c -o build/tests/crash-selftest
build/tests/crash-selftest
