#!/usr/bin/env bash
# ARM64 portability gate for the Novus OS tree.
#
# Three things are checked:
#   1. the architecture neutral subset + arch/arm64/cpu.c still compile for
#      AArch64 with warnings as errors (clang --target=aarch64-unknown-none-elf),
#   2. the ARM64 UEFI entry produces a real PE32+ / ARM64 EFI application
#      (clang aarch64-pc-windows-msvc + lld-link), validated by
#      scripts/check_arm64_image.py, and
#   3. the assembled exception vector table links into an AArch64 ELF with
#      the required 2048-byte alignment and 8192-byte size.
#
# The kernel core, the x86-only drivers and the graphics/font code that
# pulls in the filesystem are NOT portable yet; docs/ARM64 移植说明.md keeps
# the list and this gate only guards the portable subset.
set -euo pipefail
cd "$(dirname "$0")/.."

CLANG="${CLANG:-clang}"
LLD_LINK="${LLD_LINK:-lld-link}"
LD_LLD="${LD_LLD:-ld.lld}"
OUT="${OUT:-build/arm64}"
mkdir -p "$OUT"

PORTABLE_INC=(
  -Iinclude -Iinclude/uefi -Ikernel -Igraphics -Idrivers/reference/include
  -Idrivers/reference/input -Idrivers/reference/display
  -Idrivers/reference/block -Idrivers/reference/cpu
  -Idrivers/reference/memory -Idrivers/reference/bus
  -Idrivers/reference/irq -Idrivers/reference/net
)

portable_sources() {
  find drivers/reference -name '*.c' -not -path 'drivers/reference/tests/*' | sort
  printf '%s\n' arch/arm64/cpu.c graphics/nvgui.c graphics/nd_lang.c
}

fail=0
count=0
for src in $(portable_sources); do
  obj="$OUT/$(echo "$src" | tr '/' '_').o"
  count=$((count + 1))
  if ! "$CLANG" --target=aarch64-unknown-none-elf -ffreestanding -mcmodel=small \
        -nostdlib -Werror -Wall -Wextra "${PORTABLE_INC[@]}" -c "$src" -o "$obj"; then
    echo "[FAIL] arm64-portability: $src does not compile for AArch64" >&2
    fail=$((fail + 1))
  fi
done
if [ "$fail" -eq 0 ]; then
  echo "[PASS] arm64-portability: $count portable sources compile for AArch64"
fi

# 1. The ARM64 UEFI entry: COFF objects for the ARM64 UEFI ABI, linked into
#    a PE32+ image with the EFI application subsystem.
for src in arch/arm64/entry.c arch/arm64/cpu.c; do
  obj="$OUT/coff_$(basename "$src" .c).obj"
  if ! "$CLANG" --target=aarch64-pc-windows-msvc -ffreestanding -nostdlib \
        -Werror -Wall -Wextra -Iinclude -Iinclude/uefi -Iarch/arm64 -c "$src" -o "$obj"; then
    echo "[FAIL] arm64-portability: $src does not compile for the ARM64 UEFI ABI" >&2
    fail=$((fail + 1))
  fi
done
if [ "$fail" -eq 0 ]; then
  if ! "$LLD_LINK" /subsystem:efi_application /machine:arm64 /entry:efi_main \
        "/out:$OUT/NOVUS-ARM64.EFI" "$OUT/coff_entry.obj" "$OUT/coff_cpu.obj"; then
    echo "[FAIL] arm64-portability: lld-link could not produce the ARM64 image" >&2
    fail=$((fail + 1))
  elif ! python3 scripts/check_arm64_image.py "$OUT/NOVUS-ARM64.EFI"; then
    echo "[FAIL] arm64-portability: the ARM64 image failed validation" >&2
    fail=$((fail + 1))
  else
    echo "[PASS] arm64-portability: ARM64 UEFI image built and validated"
  fi
fi

# 2. Inspectable ELF with the assembled AArch64 exception vector table.
if [ "$fail" -eq 0 ]; then
  if ! "$CLANG" --target=aarch64-unknown-none-elf -ffreestanding -mcmodel=small \
        -nostdlib -Werror -Wall -Wextra -Iinclude -Iinclude/uefi -Iarch/arm64 \
        -c arch/arm64/entry.c -o "$OUT/elf_entry.o" || \
     ! "$CLANG" --target=aarch64-unknown-none-elf -ffreestanding -mcmodel=small \
        -nostdlib -Werror -Wall -Wextra -Iinclude -Iinclude/uefi -Iarch/arm64 \
        -c arch/arm64/cpu.c -o "$OUT/elf_cpu.o" || \
     ! "$CLANG" --target=aarch64-unknown-none-elf -ffreestanding \
        -c arch/arm64/vectors.S -o "$OUT/elf_vectors.o"; then
    echo "[FAIL] arm64-portability: ELF sources failed to compile/assemble" >&2
    fail=$((fail + 1))
  elif ! "$LD_LLD" -T arch/arm64/link.ld -o "$OUT/NOVUS-ARM64.elf" \
        "$OUT/elf_entry.o" "$OUT/elf_cpu.o" "$OUT/elf_vectors.o"; then
    echo "[FAIL] arm64-portability: ld.lld could not link the ARM64 ELF" >&2
    fail=$((fail + 1))
  elif ! python3 scripts/check_arm64_image.py --elf "$OUT/NOVUS-ARM64.elf"; then
    echo "[FAIL] arm64-portability: the ARM64 ELF failed validation" >&2
    fail=$((fail + 1))
  else
    echo "[PASS] arm64-portability: ARM64 ELF + vectors built and validated"
  fi
fi

if [ "$fail" -ne 0 ]; then
  echo "arm64-portability: $fail check(s) failed" >&2
  exit 1
fi
echo "arm64-portability: all checks passed"
