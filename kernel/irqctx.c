/**
 * Novus OS - "are we in an interrupt?" (acceptance 2.4, item 0061).
 * See kernel/irqctx.h.
 */

#include "kernel.h"
#include "irq.h"
#include "irqctx.h"
#include <stddef.h>

static UINT32 g_irq_depth;
static UINT32 g_irq_violations;
static UINT32 g_irq_max_depth;

void irqctx_enter(void) {
  UINT64 saved = irq_save();

  g_irq_depth++;
  if (g_irq_depth > g_irq_max_depth) {
    g_irq_max_depth = g_irq_depth;
  }
  irq_restore(saved);
}

void irqctx_leave(void) {
  UINT64 saved = irq_save();

  if (g_irq_depth > 0u) {
    g_irq_depth--;
  }
  irq_restore(saved);
}

int irqctx_active(void) { return g_irq_depth != 0u; }

UINT32 irqctx_depth(void) { return g_irq_depth; }

void irqctx_violation(const char *what) {
  UINT64 saved = irq_save();

  g_irq_violations++;
  irq_restore(saved);
  if (g_irq_violations <= 8u) {
    kputs("[IRQCTX] long operation in interrupt context: ");
    kputs(what != NULL ? what : "?");
    kputs("\n");
  }
}

UINT32 irqctx_violations(void) { return g_irq_violations; }

void irqctx_reset(void) {
  UINT64 saved = irq_save();

  g_irq_depth = 0;
  g_irq_violations = 0;
  g_irq_max_depth = 0;
  irq_restore(saved);
}
