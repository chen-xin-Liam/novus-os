#!/usr/bin/env bash
# RISC-V 64-bit portability gate for the Novus OS tree.
#
# Three things are checked:
#   1. the architecture neutral subset + arch/riscv64/cpu.c compile for
#      RV64GC with warnings as errors (clang --target=riscv64-unknown-elf),
#   2. the RISC-V UEFI entry and CPU layer compile for the same target, and
#   3. the assembled vectored trap table links into an ELF64 EM_RISCV image
#      with the required 256-byte alignment and 16 x 4-byte entries + MRET.
#
# lld-link does not accept /machine:riscv64, so this baseline produces an
# ELF64 image rather than a PE32+ EFI application; see docs/RISC-V 移植说明.md.
set -euo pipefail
cd "$(dirname "$0")/.."

CLANG="${CLANG:-clang}"
LD_LLD="${LD_LLD:-ld.lld}"
OUT="${OUT:-build/riscv64}"
mkdir -p "$OUT"

RV_TARGET="--target=riscv64-unknown-elf"
RV_FLAGS=(-march=rv64gc -mabi=lp64d -ffreestanding -mcmodel=medany -nostdlib
          -Werror -Wall -Wextra)

PORTABLE_INC=(
  -Iinclude -Iinclude/uefi -Ikernel -Igraphics -Idrivers/reference/include
  -Idrivers/reference/input -Idrivers/reference/display
  -Idrivers/reference/block -Idrivers/reference/cpu
  -Idrivers/reference/memory -Idrivers/reference/bus
  -Idrivers/reference/irq -Idrivers/reference/net
)

portable_sources() {
  find drivers/reference -name '*.c' -not -path 'drivers/reference/tests/*' | sort
  printf '%s\n' arch/riscv64/cpu.c graphics/nvgui.c graphics/nd_lang.c
}

fail=0
count=0
for src in $(portable_sources); do
  obj="$OUT/$(echo "$src" | tr '/' '_').o"
  count=$((count + 1))
  if ! "$CLANG" "$RV_TARGET" "${RV_FLAGS[@]}" "${PORTABLE_INC[@]}" \
        -c "$src" -o "$obj"; then
    echo "[FAIL] riscv64-portability: $src does not compile for RV64GC" >&2
    fail=$((fail + 1))
  fi
done
if [ "$fail" -eq 0 ]; then
  echo "[PASS] riscv64-portability: $count portable sources compile for RV64GC"
fi

for src in arch/riscv64/entry.c arch/riscv64/cpu.c arch/riscv64/trap.S; do
  obj="$OUT/$(basename "$src").o"
  if [ "$src" = "arch/riscv64/trap.S" ]; then
    if ! "$CLANG" "$RV_TARGET" -march=rv64gc -mabi=lp64d -ffreestanding \
          -c "$src" -o "$obj"; then
      echo "[FAIL] riscv64-portability: $src does not assemble" >&2
      fail=$((fail + 1))
    fi
  elif ! "$CLANG" "$RV_TARGET" "${RV_FLAGS[@]}" -Iinclude -Iinclude/uefi -Iarch/riscv64 \
        -c "$src" -o "$obj"; then
    echo "[FAIL] riscv64-portability: $src does not compile for RV64GC" >&2
    fail=$((fail + 1))
  fi
done

if [ "$fail" -eq 0 ]; then
  if ! "$LD_LLD" -T arch/riscv64/link.ld -o "$OUT/NOVUS-RISCV64.elf" \
        "$OUT/entry.c.o" "$OUT/cpu.c.o" "$OUT/trap.S.o"; then
    echo "[FAIL] riscv64-portability: ld.lld could not link the RISC-V ELF" >&2
    fail=$((fail + 1))
  elif ! python3 scripts/check_riscv64_image.py "$OUT/NOVUS-RISCV64.elf"; then
    echo "[FAIL] riscv64-portability: the RISC-V ELF failed validation" >&2
    fail=$((fail + 1))
  else
    echo "[PASS] riscv64-portability: RISC-V ELF + vectored trap table built and validated"
  fi
fi

if [ "$fail" -ne 0 ]; then
  echo "riscv64-portability: $fail check(s) failed" >&2
  exit 1
fi
echo "riscv64-portability: all checks passed"
