/**
 * Novus OS - ARM64 (AArch64) exception vector table.
 *
 * AArch64 vectors are 4 groups (current EL with SP0 / SPx, lower EL AArch64 /
 * AArch32) of 16 entries, each 128 bytes aligned to 2048 bytes. Until the
 * ARM64 kernel exception dispatcher lands, every entry routes to a minimal
 * stub that acknowledges the exception with ERET instead of hanging.
 */

    .section .vectors, "ax", %progbits
    .balign 2048
    .global arm64_vector_table
    .type arm64_vector_table, %function
arm64_vector_table:
    .rept 64
    eret
    .balign 128
    .endr
    .size arm64_vector_table, . - arm64_vector_table
