#!/usr/bin/env bash
# Force-rebuild the kernel (NOVUS.EFI) and the live ISO after a kernel-side
# source change, then re-run the headless smoke test.
set -euo pipefail
export CARGO_HOME="${CARGO_HOME:-$HOME/.cargo}"
export RUSTUP_HOME="${RUSTUP_HOME:-$HOME/.rustup}"
export PATH="$CARGO_HOME/bin:${PATH}"
cd "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
rm -f build/graphics_nd_font.o out/NOVUS.EFI out/novus-live.iso
make iso
echo "=== iso built ==="
ls -la --time-style=+%H:%M:%S out/novus-live.iso
bash scripts/font_smoke.sh > /tmp/smoke_run.log 2>&1 || true
echo "=== smoke done ==="
