# Third-party code and data

This directory is the physical boundary between Novus-origin code and
externally sourced code or data (acceptance item 0019). Nothing here is
maintained as part of the kernel, FS, graphics or application modules, and no
module may include a header from this directory directly.

| Path | Origin | License | Notes |
|---|---|---|---|
| `nuomi_pl/` | [Nuomi Language](https://github.com/Ryan-cpu-lang/Nuomi), C reference implementation and NUC toolchain | GPLv2 (see `nuomi_pl/LICENSE`) | Host-side only; the device interpreter is `apps/src/nuomi.rs` and is Novus-origin. Not linked into the EFI image. |
| `fonts/NotoSansSC-subset.ttf` | Noto Sans SC, subset for the embedded UI | SIL Open Font License 1.1 | Seeding is currently disabled in `tools/tools.mk`; the file is carried for future outline-font builds. |

## Declared exception: Unifont-derived bitmap data

The GNU Unifont derived bitmap atlas (`graphics/nd_font_data.bin`,
`graphics/nd_font_uni.c/.h`, `apps/src/unicode_data.rs`) is external in
origin — GPLv2 with the font embedding exception, as recorded in those
files' headers — but remains under `graphics/` rather than here. The reason
is structural, not an oversight: the data is consumed by assembler-level
`.incbin` in `graphics/nd_font_blob.S` and by compiler-level `#include` from
`kernel/kmain.c` and `graphics/nd_core.c`, and its generator
(`tools/fontgen/fontgen.py`) writes directly to those paths. Moving it
would require duplicate stubs in two build systems and would create two
sources of truth for a frozen ABI artifact. It is therefore registered
here as an explicit exception to item 0019, with its origin and license
already declared at each use site.

## Not third-party

`edk2/` contains Novus-authored UEFI applications built with the EDK II
framework (no EDK II sources are vendored). `user/cppcc/`, `security/tls/`
and `lib/novuslib-rs/` are Novus-origin and stay in their own modules.

## Acceptance rule

New externally sourced code or data must land under this directory with an
origin, license and import note in this table. A module that needs an
external artifact consumes the generated/public interface exposed by the
owning build rule, never the external tree itself.
