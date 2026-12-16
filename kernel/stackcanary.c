/**
 * Novus OS - runtime support for compiler-inserted stack canaries.
 *
 * With CONFIG_NOVUS_STACK_CANARY=y the kernel is built with
 * -fstack-protector-strong and -mstack-protector-guard=global: GCC loads
 * __stack_chk_guard through a reference pointer and calls this function
 * when a protected frame returns with a modified guard. The global guard
 * avoids depending on an FS-base/TLS setup that the boot path does not
 * have yet. A mismatch is a memory-corruption stop, not a soft error.
 */

#include "kernel.h"
#include "panic.h"

UINT64 __stack_chk_guard = 0x9E3779B97F4A7C15ULL;

void __stack_chk_fail(void) {
  kpanic("STACK_CANARY", "stack guard mismatch");
  for (;;) {
    /* kpanic never resumes, but keep the compiler honest about noreturn. */
  }
}
