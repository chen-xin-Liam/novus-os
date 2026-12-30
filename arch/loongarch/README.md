# Novus OS - LoongArch (LA64) port

This directory holds the LoongArch 64-bit side of the Novus OS port. Status,
build commands and remaining work are tracked in
[`docs/LoongArch 移植说明.md`](../../docs/LoongArch%20移植说明.md).

What lives here today:

- `entry.c` - the LA64 UEFI bring-up entry. It uses the shared architecture
  neutral UEFI definitions (`include/uefi/uefi.h`) and the CPU layer below:
  it reports CPUCFG/CRMD/ERA, runs `loongarch_boot_prepare()`, reads the
  firmware memory map and Graphics Output mode, prints the port status and
  returns `EFI_UNSUPPORTED`. It never pretends to boot the x86_64 kernel.
- `cpu.h` / `cpu.c` - LA64 primitives (`dbar 0`, `ibar 0`, `idle 0`,
  `invtlb` full invalidation) and CSR reads (CPUCFG, CRMD, ERA, TLBRERA), the
  eventual replacement for x86-specific inline assembly in `kernel/irq.h`
  and `kernel/msr.h`.
- `exc.S` + `link.ld` - a 256-byte aligned exception vector table with 32
  four-byte `b` entries and an `ertn` stub, linked into
  `build/loongarch/NOVUS-LOONGARCH64.elf` at `0x80002000`.

What does **not** live here yet: the kernel core (LA464 page tables, exception
dispatcher, SMP), the kernel drivers, Rust applications and a PE32+/LoongArch
EFI wrapper (lld-link has no LoongArch machine type yet). `make ARCH=loongarch`
(or `make loongarch-efi` / `make check-loongarch` / `make loongarch-iso`) runs
`scripts/loongarch-portability.sh`, which compiles the portable subset for
LA464 and validates the ELF plus every entry of its exception table.
