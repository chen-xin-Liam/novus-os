#!/usr/bin/env bash
# Host regression for acceptance section 2.2: mapping integrity, heap
# guards, free scrubbing, fault injection and a compressed soak curve;
# also checks 2.7.1 anonymous mmap/munmap with a nonzero ASLR offset.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
flags=(-DNOVUS_HOSTED_BUILD=1 -DCONFIG_NOVUS_MEM_INJECT=1
       -DCONFIG_NOVUS_ASLR=1
       -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics -Iwm/novus-wm -Ifs/novusfs -Ibuild
       -O2 -ffreestanding -fno-builtin -ffunction-sections -fdata-sections
       -Wall -Wextra -Werror)
link=(-Wl,--gc-sections)
case "$("$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -dumpmachine)" in
    *mingw*)
        link=(-Wl,--gc-sections -Wl,--image-base,0x400000 -Wl,--disable-dynamicbase)
        ;;
esac
mkdir -p build/tests out/ci
"$HOSTCC" "${flags[@]}" scripts/memory-selftest.c scripts/host_stubs.c "${link[@]}" \
    -o build/tests/memory-selftest.exe
build/tests/memory-selftest.exe | tee out/ci/memory-selftest.log
