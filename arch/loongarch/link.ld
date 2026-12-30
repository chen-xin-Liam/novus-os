/* Novus OS - LoongArch (LA64) kernel hand-off ELF layout.
 *
 * Used by the portability gate to verify the exception vector table
 * (EENTRY points at 32 four-byte branches, 128 bytes, 256-byte aligned)
 * and to produce an inspectable ELF.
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
  .excvec 0x80002000 : ALIGN(256) {
    KEEP(*(.excvec))
  }
  /DISCARD/ : {
    *(.comment) *(.note.*)
  }
}
