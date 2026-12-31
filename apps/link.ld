ENTRY(_start)
SECTIONS
{
  . = 0x400000;
  /* .bss must come last: the flat blob (objcopy -O binary) spans from the
   * first loadable byte to the last PROGBITS byte, so a .bss in the middle
   * pads the whole static range into the file - nsh/cmd carried ~3.7 MB of
   * zero padding each and the 32 MiB El Torito ESP overflowed. The NUC
   * loader maps NUC_SEG_BSS from fresh zero pages instead. */
  .text : { KEEP(*(.text._start)) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  .bss : { *(.bss .bss.*) *(COMMON) }
  /DISCARD/ : { *(.eh_frame) *(.comment) *(.note*) }
}
