# Novus OS - RISC-V 64 (RV64) port

This directory holds the RISC-V 64-bit side of the Novus OS port. Status,
build commands and remaining work are tracked in
[`docs/RISC-V 移植说明.md`](../../docs/RISC-V%20移植说明.md).

What lives here today:

- `entry.c` - the RV64 UEFI bring-up entry. It uses the shared architecture
  neutral UEFI definitions (`include/uefi/uefi.h`) and the CPU layer below:
  it reports hart/MISA/vendor, runs `riscv64_boot_prepare()`, reads the
  firmware memory map and Graphics Output mode, prints the port status and
  returns `EFI_UNSUPPORTED`. It never pretends to boot the x86_64 kernel.
- `cpu.h` / `cpu.c` - RV64 fence, WFI and CSR helpers (`mvendorid`,
  `marchid`, `mimpid`, `mhartid`, `misa`, `mstatus`), the eventual
  replacement for x86-specific inline assembly in `kernel/irq.h` and
  `kernel/msr.h`.
- `trap.S` + `link.ld` - a 256-byte aligned vectored trap table with 16
  four-byte `jal` entries (`.option norvc`) and a `mret` stub, linked into
  `build/riscv64/NOVUS-RISCV64.elf` at `0x80002000`.

What does **not** live here yet: the kernel core (Sv39/Sv48 page tables, S-mode
trap dispatcher, SMP), the kernel drivers, Rust applications and a PE32+/RISC-V
EFI wrapper (lld-link has no `/machine:riscv64` yet). `make ARCH=riscv64`
(or `make riscv64-efi` / `make check-riscv64`) runs
`scripts/riscv64-portability.sh`, which compiles the portable subset for
RV64GC and validates the ELF plus every entry of its trap table.
