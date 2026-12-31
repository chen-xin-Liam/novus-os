/* Novus OS - ARM64 (AArch64) EFI application ELF layout.
 *
 * Used by the portability gate to verify the assembled exception vector
 * table (2048-byte aligned, 8192 bytes = 4 groups x 16 entries x 128 bytes)
 * and to produce an inspectable ELF alongside the PE32+ UEFI image.
 */
ENTRY(efi_main)

SECTIONS {
  . = 0x1000;
  .text : ALIGN(16) {
    *(.text .text.*)
  }
  .rodata : ALIGN(16) {
    *(.rodata .rodata.*)
  }
  .vectors 0x4000 : ALIGN(2048) {
    KEEP(*(.vectors))
  }
  /DISCARD/ : {
    *(.comment) *(.note.*)
  }
}
