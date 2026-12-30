# Novus OS - ARM64 (AArch64) port

This directory holds the ARM64 side of the Novus OS port. The status,
the compatibility work that is already done and the remaining tasks are
tracked in [`docs/ARM64 移植说明.md`](../../docs/ARM64%20移植说明.md).

What lives here today:

- `entry.c` - the AArch64 UEFI entry point. It uses only the shared,
  architecture neutral UEFI definitions (`include/uefi/uefi.h`) and the CPU
  layer below: it reads EL/MIDR/PFR0, runs the early barriers and TLB
  invalidation, reads the firmware memory map and Graphics Output mode,
  prints the port status and returns `EFI_UNSUPPORTED`. It never pretends to
  boot the x86_64 kernel.
- `cpu.h` / `cpu.c` - AArch64 CPU primitives (`dmb sy`, `isb`, `wfi`,
  `tlbi vmalle1is`, `mrs` for `MIDR_EL1`/`MPIDR_EL1`/`CurrentEL`/
  `ID_AA64PFR0_EL1`) that will replace the x86-specific inline assembly in
  `kernel/irq.h` and `kernel/msr.h`.
- `vectors.S` + `link.ld` - a 4 x 16 entry, 2048-byte aligned, 8192-byte
  AArch64 exception vector table (currently single-instruction `eret` stubs),
  linked into `build/arm64/NOVUS-ARM64.elf` for layout validation.

What does **not** live here yet: the kernel core (page tables, exception
dispatcher, SMP), the kernel drivers and the Rust applications still target
x86_64 only. `make ARCH=arm64` (or `make arm64-efi` / `make check-portability`)
runs `scripts/arm64-portability.sh`, which compiles the shared UEFI surface,
this CPU layer, the reference drivers and the UI toolkit for AArch64, and
validates both the PE32+/ARM64 EFI image and the ELF with `.vectors`.
