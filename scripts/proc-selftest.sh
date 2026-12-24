#!/usr/bin/env bash
# Host regression for acceptance section 2.3 (process and thread).
# Links the signal, work-queue and interrupt-context modules into a host
# process with the hardware and scheduler parts stubbed out; see
# scripts/proc-selftest.c for what it asserts.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -Iwm/novus-wm -Ifs -Ifs/novusfs -Isecurity/nkm -Isecurity/novu \
    -O2 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_SCHED=1 \
    scripts/proc-selftest.c -o build/tests/proc-selftest
build/tests/proc-selftest
