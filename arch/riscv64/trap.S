/**
 * Novus OS - RISC-V 64-bit vectored trap table.
 *
 * mtvec in vectored mode holds a 256-byte aligned table of 16 entries,
 * 4 bytes each; asynchronous interrupts jump to entry 0, synchronous traps
 * jump to entry 4 * cause. Until the RISC-V kernel trap dispatcher lands,
 * every entry routes to a minimal stub that returns with MRET.
 */

    .section .trap, "ax", %progbits
    .option norvc
    .balign 256
    .global riscv64_trap_table
    .type riscv64_trap_table, %function
riscv64_trap_table:
    .rept 16
    jal zero, riscv64_trap_stub
    .endr
    .size riscv64_trap_table, . - riscv64_trap_table

    .global riscv64_trap_stub
    .type riscv64_trap_stub, %function
riscv64_trap_stub:
    mret
    .size riscv64_trap_stub, . - riscv64_trap_stub
