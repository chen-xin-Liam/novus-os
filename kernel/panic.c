/**
 * Novus OS - panic: the one path out of a fatal kernel state.
 *
 * Stop interrupts on this core, report an allowlisted stop code and paint
 * the blue screen, then park. Free-form details may contain addresses or
 * sensitive paths, so neither sink receives them. A panic may happen with
 * arbitrary locks held; do not attempt device I/O to flush the log here.
 */

#include "kernel.h"
#include "panic.h"
#include "debug_dump.h"
#include "msr.h"
#include "klog.h"
#include "../graphics/nd.h"

/* Other cores park at their next timer interrupt instead of scheduling. */
static UINT32 g_kernel_dead;

void kpanic_mark_raised(void) {
  __atomic_store_n(&g_kernel_dead, 1u, __ATOMIC_RELAXED);
}

static int panic_code_is(const char *code, const char *known) {
  if (code == 0) return 0;
  while (*code != '\0' && *code == *known) {
    code++;
    known++;
  }
  return *code == *known;
}

void kpanic(const char *code, const char *detail) {
  static const struct {
    const char *code;
    const char *line;
  } codes[] = {
    {"AP_WAKE_TIMEOUT", "[PANIC] AP_WAKE_TIMEOUT"},
    {"WORKER_INIT", "[PANIC] WORKER_INIT"},
    {"STACK_CANARY", "[PANIC] STACK_CANARY"},
    {"KERNEL_PANIC", "[PANIC] KERNEL_PANIC"},
  };
  UINTN i;

  __asm__ volatile("cli" ::: "memory");
  kpanic_mark_raised();
  (void)detail;

  for (i = 0u; i + 1u < sizeof(codes) / sizeof(codes[0]); i++) {
    if (panic_code_is(code, codes[i].code)) break;
  }
  klog_emit(KLOG_EMERG, "[HALT] panic");
  klog_emit(KLOG_EMERG, codes[i].line);
  debug_dump_panic(codes[i].code, detail);

  /* A panic before display initialization has only the log record. */
  nd_bsod(codes[i].code, 0);

  for (;;) {
    cpu_halt();
  }
}

/* Called from the timer path on cores that are not the one that panicked. */
int kpanic_raised(void) {
  return (int)__atomic_load_n(&g_kernel_dead, __ATOMIC_RELAXED);
}
