/* Novus OS - RISC-V 64-bit kernel hand-off ELF layout.
 *
 * Used by the portability gate to verify the vectored trap table
 * (256-byte aligned, 64 bytes = 16 entries x 4 bytes) and to produce an
 * inspectable ELF alongside the UEFI bring-up entry.
 */
ENTRY(efi_main)

SECTIONS {
  . = 0x80000000;
  .text : ALIGN(16) {
    *(.text .text.*)
  }
  .rodata : ALIGN(16) {
    *(.rodata .rodata.*)
  }
  .trap 0x80002000 : ALIGN(256) {
    KEEP(*(.trap))
  }
  /DISCARD/ : {
    *(.comment) *(.note.*)
  }
}
