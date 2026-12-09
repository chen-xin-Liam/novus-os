#!/bin/bash
# Compile arch/x86_64/boot/stage3.c with CONFIG_NOVUS_INSTALLER_TEXT=1.
#
# The text installer is switched off in every shipped image (the default in
# stage3.c is 0), so nothing built by `make` ever type-checks the code inside
# `#if CONFIG_NOVUS_INSTALLER && CONFIG_NOVUS_INSTALLER_TEXT`. That block had
# already rotted once: the disk filter passed the GPT type macros - which
# expand to brace initialisers - straight to memcmp, which only fails to
# compile when the block is enabled. Compiling it here keeps the alternative
# install path honest without changing the default build.
#
# Usage: scripts/check-stage3-installer-text.sh   (from the repo root)
set -u

CC="${CC:-x86_64-w64-mingw32-gcc}"
SRC=arch/x86_64/boot/stage3.c
OUT="${OUT:-build/check-stage3-installer-text.o}"

if ! command -v "$CC" >/dev/null 2>&1; then
    echo "skip: $CC not found"
    exit 0
fi

# Reuse the include paths and -D switches from the normal build so the check
# cannot drift from it, but compile stage3.c alone with the text installer on.
# -B because the object is usually newer than the source after a build, and
# `make -n` would then print nothing at all.
MAKE_N="$(make -B -n build/arch_x86_64_boot_stage3.o 2>/dev/null | tail -1)"
case "$MAKE_N" in
    *" -c $SRC "*) ;;
    *)
        echo "skip: could not recover the stage3 compile line" >&2
        exit 0
        ;;
esac

CMD="${MAKE_N/ -o build\/arch_x86_64_boot_stage3.o/ -DCONFIG_NOVUS_INSTALLER_TEXT=1 -o $OUT}"
# shellcheck disable=SC2086
if ! $CMD; then
    echo "FAIL: stage3.c does not compile with CONFIG_NOVUS_INSTALLER_TEXT=1" >&2
    exit 1
fi

echo "ok: stage3.c compiles with the text installer enabled"
