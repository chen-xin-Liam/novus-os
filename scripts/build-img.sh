#!/usr/bin/env bash
# Rebuild the NovusFS system partition image from current source.
set -euo pipefail
export CARGO_HOME="${CARGO_HOME:-$HOME/.cargo}"
export RUSTUP_HOME="${RUSTUP_HOME:-$HOME/.rustup}"
export PATH="$CARGO_HOME/bin:${PATH}"
cd "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
rm -f out/novus.img build/tools/mkfsnovus build/tools/tools_mkfsnovus_mkfsnovus.o
make out/novus.img
python3 scripts/inspect_img.py out/novus.img
