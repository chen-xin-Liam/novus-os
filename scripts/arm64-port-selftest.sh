#!/usr/bin/env bash
# Host-side regression for the shared ARM64 desktop/server layers.
# Compiles the portable command engine and framebuffer renderer with the host
# compiler and checks behavior/clipping without needing QEMU or cross tools.
set -euo pipefail
cd "$(dirname "$0")/.."

HOSTCC="${HOSTCC:-cc}"
mkdir -p build/tests

"$HOSTCC" -std=c11 -O2 -Wall -Wextra -Werror \
  -Iinclude/uefi -Iarch/arm64/port \
  -Idrivers/reference/include -Idrivers/reference/display \
  scripts/arm64-port-selftest.c \
  arch/arm64/port/arm64_shell.c \
  arch/arm64/port/gfx.c \
  drivers/reference/display/surface.c \
  -o build/tests/arm64-port-selftest.exe
build/tests/arm64-port-selftest.exe
