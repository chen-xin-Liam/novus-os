#!/usr/bin/env bash
# Host selftest for tools/phonekit/phonekit.py (fastboot/recovery packages).
set -u
cd "$(dirname "$0")/.."
exec python3 scripts/phonekit-selftest.py "$@"
