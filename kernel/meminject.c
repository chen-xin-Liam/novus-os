/**
 * Novus OS - memory fault injection, built only when configured.
 *
 * This file is deliberately tiny and free of allocator dependencies: the
 * heap calls consume_alloc() at its entry, tests schedule a failure and
 * check that the caller sees NULL. Keeping the state here means a release
 * build with CONFIG_NOVUS_MEM_INJECT=0 does not link this object at all.
 */

#include "kernel.h"
#if CONFIG_NOVUS_MEM_INJECT
#include "meminject.h"

static UINT64 g_alloc_calls;
static UINT64 g_fail_at;

void mem_inject_reset(void) {
  g_alloc_calls = 0u;
  g_fail_at = 0u;
}

void mem_inject_fail_alloc_at(UINT64 nth) { g_fail_at = nth; }

UINT64 mem_inject_alloc_calls(void) { return g_alloc_calls; }

int mem_inject_consume_alloc(void) {
  g_alloc_calls++;
  if (g_fail_at != 0u && g_alloc_calls == g_fail_at) {
    g_fail_at = 0u; /* one shot: the next allocation must work again */
    return 1;
  }
  return 0;
}

void mem_inject_flip(void *addr) {
  UINT8 *p = (UINT8 *)addr;

  if (p != 0) *p ^= 0xFFu;
}

#endif /* CONFIG_NOVUS_MEM_INJECT */
