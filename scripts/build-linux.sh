#!/usr/bin/env bash
# Build Novus OS on a Linux host (no MSYS2, no Visual Studio).
#
#   scripts/build-linux.sh                # out/novus-desktop.img + out/novus-live.iso
#   JOBS=8 scripts/build-linux.sh         # parallel make (default: nproc)
#   TARGETS="iso" scripts/build-linux.sh  # any make target list
#
# Why a script at all: the Makefile's default CROSS prefix (x86_64-w64-mingw32-)
# is exactly what the Debian/Ubuntu packages install, so `make disk-img iso` is
# enough - but only once the environment has the pieces the recipes assume:
#
#   gcc-mingw-w64-x86-64 g++-mingw-w64-x86-64 binutils-mingw-w64-x86-64  PE32+ EFI link
#   gcc-mingw-w64-i686                                                  the WOW32 PE32 demo
#   clang                                                               imgview JPEG, nus-python core
#   cargo + rustup targets x86_64-pc-windows-msvc / x86_64-unknown-none  Rust static libs
#   python3, make, git                                                  generators and tooling
#
# The Rust library is built for x86_64-pc-windows-msvc even here: that target
# emits COFF objects, which the mingw PE linker takes directly, and it needs no
# MSVC installed (crate-type staticlib, no_std, no dependencies).
#
# Settings it inherits from the environment: CC/CROSS, JOBS, TARGETS, LOG.

set -uo pipefail

cd "$(dirname "$0")/.." || exit 1

JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
TARGETS="${TARGETS:-disk-img iso}"
LOG="${LOG:-out/build-linux.log}"
mkdir -p out

fail=0
need() {
    if command -v "$1" >/dev/null 2>&1; then
        printf '  ok   %s\n' "$1"
    else
        printf '  MISS %s   (%s)\n' "$1" "$2"
        fail=1
    fi
}

echo "== toolchain =="
need x86_64-w64-mingw32-gcc  "apt install gcc-mingw-w64-x86-64"
need x86_64-w64-mingw32-g++  "apt install g++-mingw-w64-x86-64"
need x86_64-w64-mingw32-objcopy "apt install binutils-mingw-w64-x86-64"
need i686-w64-mingw32-gcc    "apt install gcc-mingw-w64-i686"
need clang                   "apt install clang"
need python3                 "apt install python3"
need make                    "apt install make"
need cargo                   "curl https://sh.rustup.rs | sh -s -- -y"
if [ "$fail" -ne 0 ]; then
    echo
    echo "missing tools above; nothing was built"
    exit 2
fi

echo "== rust targets =="
for t in x86_64-pc-windows-msvc x86_64-unknown-none; do
    if rustup target list --installed 2>/dev/null | grep -qx "$t"; then
        printf '  ok   %s\n' "$t"
    else
        echo "  add  $t"
        rustup target add "$t" || exit 2
    fi
done

echo "== make $TARGETS (-j$JOBS) =="
make "-j$JOBS" $TARGETS 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}
echo "exit=$rc   (log: $LOG)"
[ "$rc" -eq 0 ] || exit "$rc"

echo "== artifacts =="
for f in out/NOVUS.EFI out/novus.img out/novus-desktop.img out/novus-shell.img out/novus-live.iso; do
    [ -f "$f" ] && printf '  %10s  %s\n' "$(wc -c < "$f")" "$f"
done
exit 0
