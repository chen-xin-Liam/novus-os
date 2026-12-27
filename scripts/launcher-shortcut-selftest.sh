#!/usr/bin/env bash
# Host regression for the KDE-inspired Alt+Space launcher shortcut.
set -euo pipefail
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests
"$HOSTCC" -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Igraphics -O2 -Wall -Wextra -Werror \
    scripts/launcher-shortcut-selftest.c -o build/tests/launcher-shortcut-selftest
build/tests/launcher-shortcut-selftest
