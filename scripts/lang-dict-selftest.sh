#!/usr/bin/env bash
# Host regression for the generated UI string table (graphics/nd_lang_dict.c).
#
# The table is binary-searched by UTF-8 bytes, so it has to be sorted and every
# key in it has to be reachable. One hand-added row sat two places late, which
# made three strings unfindable, and the hand-rewritten lookup wrapped to
# SIZE_MAX for a key smaller than the first entry. This builds the shipped
# table plus the shipped lookup and checks both properties, the untranslated
# path, and the language gate in nd_lang.c.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Iinclude -Ikernel -Igraphics \
    -O1 -ffreestanding -fno-builtin -Wall -Wextra -Werror \
    -DCONFIG_BIOS_BOOT=0 -DCONFIG_NOVUS_DWM=0 \
    scripts/lang-dict-selftest.c graphics/nd_lang.c \
    -o build/tests/lang-dict-selftest
build/tests/lang-dict-selftest
