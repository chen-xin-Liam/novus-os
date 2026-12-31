#!/usr/bin/env bash
# LoongArch (LA64) portability gate for the Novus OS tree.
#
# Three things are checked:
#   1. the architecture neutral subset + arch/loongarch/cpu.c compile for
#      LA464 with warnings as errors (clang --target=loongarch64),
#   2. the LoongArch UEFI entry and CPU layer compile for the same target, and
#   3. the assembled exception vector table links into an ELF64 EM_LOONGARCH
#      image with the required 256-byte alignment and 32 four-byte branches.
#
# lld-link has no LoongArch machine type, so this baseline produces an
# ELF64 image rather than a PE32+ EFI application; see
# docs/LoongArch 移植说明.md.
set -euo pipefail
cd "$(dirname "$0")/.."

CLANG="${CLANG:-clang}"
LD_LLD="${LD_LLD:-ld.lld}"
OUT="${OUT:-build/loongarch}"
mkdir -p "$OUT"

LA_TARGET="--target=loongarch64-unknown-none-elf"
LA_FLAGS=(-march=la464 -mabi=lp64d -ffreestanding -mcmodel=medium -nostdlib
          -Werror -Wall -Wextra)
# The EFI application must be position independent and reachable through the
# normal (small) code model, because UEFI loads it at an address of its own
# choosing rather than at 0x80000000.
EFI_FLAGS=(-march=la464 -mabi=lp64d -ffreestanding -mcmodel=normal -nostdlib
           -fno-pic -fno-pie -Werror -Wall -Wextra)

PORTABLE_INC=(
  -Iinclude -Iinclude/uefi -Ikernel -Igraphics -Idrivers/reference/include
  -Idrivers/reference/input -Idrivers/reference/display
  -Idrivers/reference/block -Idrivers/reference/cpu
  -Idrivers/reference/memory -Idrivers/reference/bus
  -Idrivers/reference/irq -Idrivers/reference/net
)

portable_sources() {
  find drivers/reference -name '*.c' -not -path 'drivers/reference/tests/*' | sort
  printf '%s\n' arch/loongarch/cpu.c graphics/nvgui.c graphics/nd_lang.c
}

fail=0
count=0
for src in $(portable_sources); do
  obj="$OUT/$(echo "$src" | tr '/' '_').o"
  count=$((count + 1))
  if ! "$CLANG" "$LA_TARGET" "${LA_FLAGS[@]}" "${PORTABLE_INC[@]}" \
        -c "$src" -o "$obj"; then
    echo "[FAIL] loongarch-portability: $src does not compile for LA464" >&2
    fail=$((fail + 1))
  fi
done
if [ "$fail" -eq 0 ]; then
  echo "[PASS] loongarch-portability: $count portable sources compile for LA464"
fi

for src in arch/loongarch/entry.c arch/loongarch/cpu.c; do
  obj="$OUT/$(basename "$src" .c).o"
  if ! "$CLANG" "$LA_TARGET" "${LA_FLAGS[@]}" -Iinclude -Iinclude/uefi -Iarch/loongarch \
        -c "$src" -o "$obj"; then
    echo "[FAIL] loongarch-portability: $src does not compile for LA464" >&2
    fail=$((fail + 1))
  fi
done
if ! "$CLANG" "$LA_TARGET" -march=la464 -mabi=lp64d -ffreestanding \
      -c arch/loongarch/exc.S -o "$OUT/exc.o"; then
  echo "[FAIL] loongarch-portability: arch/loongarch/exc.S does not assemble" >&2
  fail=$((fail + 1))
fi

if [ "$fail" -eq 0 ]; then
  if ! "$LD_LLD" -T arch/loongarch/link.ld -o "$OUT/NOVUS-LOONGARCH64.elf" \
        "$OUT/entry.o" "$OUT/cpu.o" "$OUT/exc.o"; then
    echo "[FAIL] loongarch-portability: ld.lld could not link the LoongArch ELF" >&2
    fail=$((fail + 1))
  elif ! python3 scripts/check_loongarch_image.py "$OUT/NOVUS-LOONGARCH64.elf"; then
    echo "[FAIL] loongarch-portability: the LoongArch ELF failed validation" >&2
    fail=$((fail + 1))
  else
    echo "[PASS] loongarch-portability: LoongArch ELF + exception table built and validated"
  fi
fi

# The firmware-loadable PE32+ / LoongArch application. The kernel hand-off ELF
# above is linked at 0x80000000 and is not something a UEFI loader can enter;
# this image is linked at 0, converted with GNU objcopy and then given a
# .reloc section so the firmware may load it at any address.
if [ "$fail" -eq 0 ]; then
  OBJCOPY="${LOONGARCH_OBJCOPY:-loongarch64-linux-gnu-objcopy}"
  if ! "$CLANG" "$LA_TARGET" "${EFI_FLAGS[@]}" -Iinclude -Iinclude/uefi -Iarch/loongarch \
        -c arch/loongarch/entry.c -o "$OUT/efi_entry.o" || \
     ! "$CLANG" "$LA_TARGET" "${EFI_FLAGS[@]}" -Iinclude -Iinclude/uefi -Iarch/loongarch \
        -c arch/loongarch/cpu.c -o "$OUT/efi_cpu.o" || \
     ! "$CLANG" "$LA_TARGET" -march=la464 -mabi=lp64d -ffreestanding \
        -c arch/loongarch/exc.S -o "$OUT/efi_exc.o"; then
    echo "[FAIL] loongarch-portability: EFI application sources failed to compile" >&2
    fail=$((fail + 1))
  elif ! "$LD_LLD" -T arch/loongarch/efi.ld -o "$OUT/efi_app.elf" \
        "$OUT/efi_entry.o" "$OUT/efi_cpu.o" "$OUT/efi_exc.o"; then
    echo "[FAIL] loongarch-portability: ld.lld could not link the EFI application" >&2
    fail=$((fail + 1))
  elif ! "$OBJCOPY" -O pei-loongarch64 --subsystem 10 \
        "$OUT/efi_app.elf" "$OUT/efi_app.efi"; then
    echo "[FAIL] loongarch-portability: objcopy could not produce a PE32+ image" >&2
    fail=$((fail + 1))
  elif ! python3 scripts/pe_reloc.py "$OUT/efi_app.efi" "$OUT/NOVUS-LOONGARCH64.EFI"; then
    echo "[FAIL] loongarch-portability: the PE image failed relocation patching" >&2
    fail=$((fail + 1))
  elif ! python3 scripts/check_loongarch_efi.py "$OUT/NOVUS-LOONGARCH64.EFI"; then
    echo "[FAIL] loongarch-portability: the LoongArch EFI image failed validation" >&2
    fail=$((fail + 1))
  else
    echo "[PASS] loongarch-portability: LoongArch PE32+ EFI image built and validated"
  fi
fi

if [ "$fail" -ne 0 ]; then
  echo "loongarch-portability: $fail check(s) failed" >&2
  exit 1
fi
echo "loongarch-portability: all checks passed"
