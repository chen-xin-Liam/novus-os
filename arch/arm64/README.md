# Novus OS - ARM64 (AArch64) port

This directory holds the ARM64 side of the Novus OS port. The status, the
compatibility work that is already done and the remaining tasks are tracked in
[`docs/ARM64 移植说明.md`](../../docs/ARM64%20移植说明.md).

What lives here today:

- `entry.c` - the AArch64 UEFI bring-up entry point. It uses only the shared,
  architecture neutral UEFI definitions (`include/uefi/uefi.h`) and the CPU
  layer below: it reads EL/MIDR/PFR0, runs the early barriers and TLB
  invalidation, reads the firmware memory map and Graphics Output mode,
  prints the port status and returns `EFI_SUCCESS`.
- `cpu.h` / `cpu.c` - AArch64 CPU primitives (`dmb sy`, `isb`, `wfi`,
  `tlbi vmalle1is`, `mrs` for `MIDR_EL1`/`MPIDR_EL1`/`CurrentEL`/
  `ID_AA64PFR0_EL1`, generic timer counters `CNTFRQ_EL0`/`CNTVCT_EL0`/
  `CNTPCT_EL0`, `VBAR_EL1` and `arm64_install_vectors`).
- `vectors.S` + `link.ld` - a 4 x 16 entry, 2048-byte aligned, 8192-byte
  AArch64 exception vector table (currently single-instruction `eret` stubs),
  linked into `build/arm64/NOVUS-ARM64.elf` for layout validation.
- `port/platform.{h,c}` - shared UEFI platform layer: console output and
  formatting, CPU/memory/GOP reports, GOP mode selection bound to the
  reference display surface, keyboard and optional SimplePointer polling,
  firmware RTC, `ResetSystem`, and ARM64 generic-timer uptime.
- `port/gfx.{h,c}` + `port/gfx_font.h` - framebuffer primitives on top of
  `drivers/reference/display/surface.c` and the self-developed 95x7 Novus
  ASCII glyph table extracted from `graphics/nd_font.c`.
- `port/arm64_shell.{h,c}` - shared command engine used by both the desktop
  terminal and the server console (help/ver/uname/arch/cpu/mem/fb/time/
  uptime/hostname/status/services/service/theme/accent/open/echo/clear/close/
  reboot/poweroff/halt plus the service supervisor).
- `port/desktop_main.c` - **Desktop Edition** (`NOVUS-ARM64-DESKTOP.EFI`):
  GOP GUI with wallpaper, top bar clock, desktop icons, dock, draggable
  windows (About / Terminal / Settings / System), SimplePointer cursor,
  F1-F4 shortcuts, theme/accent settings, power confirmation, and a text-mode
  fallback when GOP is unavailable.
- `port/server_main.c` - **Server Edition** (`NOVUS-ARM64-SERVER.EFI`):
  headless text/serial UEFI application with CPU/memory/firmware/console
  reports, `novusd`/`watchdog`/`netd`/`httpd` services and interactive
  management shell. No GOP is required.
- `port/runtime_support.c` - freestanding `memset`/`memcpy`/`memmove`/
  `memcmp` for the no-CRT UEFI applications.

What does **not** live here yet: the kernel core (page tables, exception
dispatcher, SMP), the kernel drivers and the Rust applications still target
x86_64 only. `make ARCH=arm64` (or `make arm64-efi` / `make check-portability`)
runs `scripts/arm64-portability.sh`, which compiles the shared UEFI surface,
this CPU layer, the reference drivers, the shared platform/graphics/shell
code and both editions, and validates the five PE32+/ARM64 EFI images
(bring-up, Desktop, Server, Desktop smoke, Server smoke) and the ELF with
`.vectors`. `make arm64-iso` packages both Desktop (`out/novus-arm64.iso`)
and Server (`out/novus-arm64-server.iso`) UEFI ISO images; these are UEFI
application images, not full Novus kernel install discs. The host regression
`scripts/arm64-port-selftest.sh` covers the shared shell and graphics layers.
