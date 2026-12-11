# Build environment

This file records the host toolchain the Novus OS release is built and
verified with. The machine-readable source of truth is `deps.lock` at the
repository root; `scripts/toolchain_check.py` compares the installed tools
against it and runs as part of `make check`.

## Pinned versions

| Tool | Version | Role |
|---|---|---|
| `x86_64-w64-mingw32-gcc` | 14-win32 | Cross compiler for the kernel, drivers, filesystem and graphics stack (freestanding, `-ffreestanding`) |
| `x86_64-w64-mingw32-g++` | 14-win32 | Cross compiler for the C++98 Win32 compatibility samples |
| `x86_64-w64-mingw32-ld` | 2.44 | Cross linker; produces the PE/COFF EFI image and the Win32 `.exe` samples |
| `x86_64-w64-mingw32-objcopy` | 2.44 | Converts the flat Rust blobs and trampoline into raw binaries for embedding |
| `x86_64-w64-mingw32-windres` | 2.44 | Compiles `.rc` resource scripts for the Win32 samples |
| `gcc` | 14.2.0 | Host compiler for the image/disk/package tools and the C self-tests |
| `ld` | 2.44 | Host linker for the same tools |
| `rustc` / `cargo` | 1.100.1 | Builds the `no_std` user-space applications and `novuslib-rs` for `x86_64-unknown-none` |
| `python3` | 3.13.5 | Build scripts, generators and the local CI |
| `make` | 4.4.1 | Build driver |
| `qemu-system-x86_64` | 10.0.13 | Boot smoke tests and the installer end-to-end test (optional) |

### NASM

Novus OS does **not** use NASM. The assembly in `arch/x86_64/` and
`graphics/nd_font_blob.S` is written for the GNU assembler and compiled by
`x86_64-w64-mingw32-gcc -c`, so no NASM installation is required. A host with
NASM installed is unaffected; the version is simply not pinned because the
tool is not part of the build.

## Installing the toolchain

Debian / Ubuntu:

```bash
apt-get install -y mingw-w64 gcc binutils rustup python3 make qemu-system-x86
rustup toolchain install stable
rustup target add x86_64-unknown-none
```

The Rust crates build for `x86_64-unknown-none`, so the host toolchain needs
`rustup target add x86_64-unknown-none` as well. `rustup component add
clippy rustfmt` is needed for `make check-lint`.

## Verifying the environment

```bash
make check          # runs the toolchain gate among the other fast gates
python3 scripts/toolchain_check.py
```

The check compares each tool's `--version` output with the pinned entry in
`deps.lock`. A mismatch on a required toolchain entry fails the build; set
`NOVUS_TOOLCHAIN_STRICT=0` to downgrade the comparison to a warning while
you are migrating to a newer toolchain.

## Reproducible builds

Two settings make a rebuild of the same sources byte-identical:

- `SOURCE_DATE_EPOCH` is pinned by the Makefile (default `1767225600`,
  i.e. 2026-01-01T00:00:00Z). The kernel prints `__DATE__`/`__TIME__` at
  boot, and the compiler honours `SOURCE_DATE_EPOCH` for those macros.
  Override it to stamp a real release date.
- The PE/COFF link commands pass `-Wl,--no-insert-timestamp`, so the image
  header timestamp stays at zero instead of the wall clock.

Verify with:

```bash
make clean && make -j"$(nproc)" all
find out -type f | sort | xargs sha256sum > /tmp/h1.txt
make clean && make -j"$(nproc)" all
find out -type f | sort | xargs sha256sum > /tmp/h2.txt
diff /tmp/h1.txt /tmp/h2.txt && echo reproducible
```

## Host resource paths

`configs/host_paths.mk` (Make) and `configs/host_paths.sh` (shell) hold the
host-side paths — repository root, output and build directories, and the
OVMF firmware location. Every value is overridable from the environment, so
an installation can be relocated without editing a script:

```bash
OVMF_DIR=/opt/firmware make smoke
```

Guest-side paths (the `/Novus`, `/.novusfs` trees) are part of the on-disk
format and live in `kernel/nvus_paths.h`; they are not configurable.
