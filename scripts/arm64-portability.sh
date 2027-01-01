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

# 1b. The Desktop and Server editions: both share the portable platform
#     layer, framebuffer renderer and command engine; they add bootable
#     PE32+/ARM64 UEFI apps on top of the bring-up entry above. The *-SMOKE
#     variants run a short scripted session and return EFI_SUCCESS, so the
#     firmware boot test can prove each edition actually executed.
COFF_PORT_INC=(
  -Iarch/arm64 -Iarch/arm64/port -Iinclude -Iinclude/uefi
  -Idrivers/reference/include -Idrivers/reference/display
)
COFF_COMMON_OBJS=()
if [ "$fail" -eq 0 ]; then
  for src in arch/arm64/cpu.c \
             arch/arm64/port/platform.c \
             arch/arm64/port/gfx.c \
             arch/arm64/port/arm64_shell.c \
             arch/arm64/port/runtime_support.c \
             drivers/reference/display/surface.c \
             drivers/reference/display/gop_fb.c; do
    obj="$OUT/coff_port_$(basename "$src" .c).obj"
    COFF_COMMON_OBJS+=("$obj")
    if ! "$CLANG" --target=aarch64-pc-windows-msvc -ffreestanding -fno-builtin \
          -nostdlib -Werror -Wall -Wextra "${COFF_PORT_INC[@]}" \
          -c "$src" -o "$obj"; then
      echo "[FAIL] arm64-portability: $src does not compile for the ARM64 UEFI port" >&2
      fail=$((fail + 1))
    fi
  done
fi

if [ "$fail" -eq 0 ]; then
  # edition|source|smoke|image-name|required marker
  build_edition() {
    local edition="$1" src="$2" smoke="$3" name="$4" marker="$5"
    local obj="$OUT/coff_port_${edition}${smoke:+_smoke}.obj"
    local img="$OUT/$name"
    local defs=()
    if [ -n "$smoke" ]; then
      defs=(-DNOVUS_ARM64_SMOKE)
    fi
    if ! "$CLANG" --target=aarch64-pc-windows-msvc -ffreestanding -fno-builtin \
          -nostdlib -Werror -Wall -Wextra "${defs[@]}" "${COFF_PORT_INC[@]}" \
          -c "$src" -o "$obj"; then
      echo "[FAIL] arm64-portability: $src${smoke:+ (smoke)} does not compile" >&2
      return 1
    fi
    if ! "$LLD_LINK" /subsystem:efi_application /machine:arm64 /entry:efi_main \
          "/out:$img" "$obj" "${COFF_COMMON_OBJS[@]}"; then
      echo "[FAIL] arm64-portability: lld-link could not build $name" >&2
      return 1
    fi
    if ! python3 scripts/check_arm64_image.py "$img" --contains "$marker"; then
      echo "[FAIL] arm64-portability: $name failed validation" >&2
      return 1
    fi
    return 0
  }

  if build_edition desktop arch/arm64/port/desktop_main.c "" \
        NOVUS-ARM64-DESKTOP.EFI "NOVUS-ARM64-DESKTOP.EFI" && \
     build_edition server arch/arm64/port/server_main.c "" \
        NOVUS-ARM64-SERVER.EFI "NOVUS-ARM64-SERVER.EFI" && \
     build_edition desktop arch/arm64/port/desktop_main.c smoke \
        NOVUS-ARM64-DESKTOP-SMOKE.EFI "[ARM64-SMOKE] desktop ok" && \
     build_edition server arch/arm64/port/server_main.c smoke \
        NOVUS-ARM64-SERVER-SMOKE.EFI "[ARM64-SMOKE] server ok"; then
    echo "[PASS] arm64-portability: Desktop/Server ARM64 UEFI images built and validated"
  else
    fail=$((fail + 1))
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
