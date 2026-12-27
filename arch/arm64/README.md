# Novus OS - ARM64 (AArch64) port

This directory holds the ARM64 side of the Novus OS port. The status,
the compatibility work that is already done and the remaining tasks are
tracked in [`docs/ARM64 移植说明.md`](../../docs/ARM64%20移植说明.md).

What lives here today:

- `entry.c` - the AArch64 UEFI entry point. It uses only the shared,
  architecture neutral UEFI definitions (`include/uefi/uefi.h`): it reads
  the firmware memory map and the Graphics Output mode, prints the port
  status and returns `EFI_UNSUPPORTED`. It never pretends to boot the
  x86_64 kernel.

What does **not** live here yet: the kernel core (page tables, exceptions,
SMP), the kernel drivers and the Rust applications still target x86_64
only. The portable subset is guarded by `make check-portability`
(`scripts/arm64-portability.sh`), which compiles the shared UEFI surface,
the reference drivers and the UI toolkit for AArch64 and validates the
PE32+/ARM64 EFI image this directory produces.
