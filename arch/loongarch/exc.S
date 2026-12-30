/**
 * Novus OS - LoongArch (LA64) exception vector table.
 *
 * EENTRY holds the base address of a table of 32 four-byte branch
 * instructions, one per exception type (0 = INT, 1 = PIL, 2 = PIE, 3 = PFM,
 * 4 = PME, 5 = TBR, 6 = SYS, 7 = ADE, 8 = ALE, 9 = SYS, 10 = FPD, ...).
 * Until the LoongArch kernel dispatcher lands, every entry routes to a
 * minimal stub that returns with ERET.
 */

    .section .excvec, "ax", %progbits
    .balign 256
    .global loongarch_exc_table
    .type loongarch_exc_table, %function
loongarch_exc_table:
    .rept 32
    b loongarch_exc_stub
    .endr
    .size loongarch_exc_table, . - loongarch_exc_table

    .global loongarch_exc_stub
    .type loongarch_exc_stub, %function
loongarch_exc_stub:
    ertn
    .size loongarch_exc_stub, . - loongarch_exc_stub
