/* Novus OS - LoongArch EFI application link script.
 *
 * UEFI loads a PE image at ImageBase unless the file carries base
 * relocations, so the image is linked at 0 and converted to
 * PE32+/LoongArch by loongarch64-linux-gnu-objcopy.
 *
 * Every section starts on a 0x1000 boundary: objcopy maps ELF sections to
 * PE sections one to one and keeps their addresses, so a section at 0x870
 * would produce a PE whose SectionAlignment (0x1000) does not divide its
 * VirtualAddress - a firmware is free to reject that.
 *
 * The ELF version of the same objects (link.ld) keeps the kernel hand-off
 * addresses at 0x80000000; this file is only for the firmware-loadable EFI
 * application.
 */
ENTRY(efi_main)

SECTIONS {
  . = 0;
  .text 0x1000 : {
    *(.text .text.*)
  }
  .rodata 0x2000 : {
    *(.rodata .rodata.*)
  }
  .data 0x3000 : {
    *(.data .data.*)
    *(.got .got.*)
    *(.sdata .sdata.*)
  }
  .excvec 0x4000 : ALIGN(256) {
    KEEP(*(.excvec))
  }
  .bss 0x5000 : {
    *(.bss .bss.*)
    *(COMMON)
  }
  /DISCARD/ : {
    *(.comment) *(.note.*) *(.eh_frame)
  }
}
