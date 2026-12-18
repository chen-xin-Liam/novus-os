/**
 * Novus OS - the kernel work queue (acceptance 2.3 item 0058, 2.4 item 0061).
 * See kernel/workqueue.h.
 */

#include "kernel.h"
#include "irq.h"
#include "irqctx.h"
#include "workqueue.h"
#include <stddef.h>

typedef struct {
  work_fn_t   fn;
  void       *arg;
  const char *name;
} work_item_t;

static work_item_t g_queue[WORKQUEUE_MAX];
static UINT32      g_head;
static UINT32      g_tail;
static UINT32      g_depth;
static UINT32      g_peak;
static UINT32      g_ran;
static UINT32      g_dropped;
static int         g_ready;

void workqueue_init(void) {
  UINT64 saved = irq_save();

  memset(g_queue, 0, sizeof(g_queue));
  g_head = 0;
  g_tail = 0;
  g_depth = 0;
  g_peak = 0;
  g_ran = 0;
  g_dropped = 0;
  g_ready = 1;
  irq_restore(saved);
}

int workqueue_push(work_fn_t fn, void *arg, const char *name) {
  UINT64 saved;
  int    result = 0;

  if (fn == NULL) {
    return -1;
  }
  saved = irq_save();
  if (!g_ready) {
    irq_restore(saved);
    return -1;
  }
  if (g_depth >= WORKQUEUE_MAX) {
    /* Full. The item is dropped and counted: the work items are periodic
     * housekeeping, and the next round does the same thing again. */
    g_dropped++;
    result = -1;
  } else {
    g_queue[g_tail].fn = fn;
    g_queue[g_tail].arg = arg;
    g_queue[g_tail].name = name;
    g_tail = (g_tail + 1u) % WORKQUEUE_MAX;
    g_depth++;
    if (g_depth > g_peak) {
      g_peak = g_depth;
    }
  }
  irq_restore(saved);
  return result;
}

UINT32 workqueue_run(UINT32 max_items) {
  UINT32 ran = 0;

  /* The whole point of the queue is that the work runs somewhere blocking
   * is allowed. Running it from an interrupt handler would put back
   * exactly the problem the queue was built to solve. */
  if (irqctx_active()) {
    irqctx_violation("workqueue_run");
    return 0;
  }
  while (ran < max_items) {
    work_fn_t   fn;
    void       *arg;
    const char *name;
    UINT64      saved = irq_save();

    if (g_depth == 0u) {
      irq_restore(saved);
      break;
    }
    fn = g_queue[g_head].fn;
    arg = g_queue[g_head].arg;
    name = g_queue[g_head].name;
    g_queue[g_head].fn = NULL;
    g_queue[g_head].arg = NULL;
    g_queue[g_head].name = NULL;
    g_head = (g_head + 1u) % WORKQUEUE_MAX;
    g_depth--;
    irq_restore(saved);

    if (fn != NULL) {
      fn(arg);
      ran++;
      saved = irq_save();
      g_ran++;
      irq_restore(saved);
    }
    (void)name;
  }
  return ran;
}

UINT32 workqueue_pending(void) {
  UINT64 saved = irq_save();
  UINT32 depth = g_depth;

  irq_restore(saved);
  return depth;
}

UINT32 workqueue_ran(void) {
  UINT64 saved = irq_save();
  UINT32 ran = g_ran;

  irq_restore(saved);
  return ran;
}

UINT32 workqueue_dropped(void) {
  UINT64 saved = irq_save();
  UINT32 dropped = g_dropped;

  irq_restore(saved);
  return dropped;
}

UINT32 workqueue_peak(void) {
  UINT64 saved = irq_save();
  UINT32 peak = g_peak;

  irq_restore(saved);
  return peak;
}

UINT32 workqueue_purge(void) {
  UINT64 saved = irq_save();
  UINT32 dropped = g_depth;

  memset(g_queue, 0, sizeof(g_queue));
  g_head = 0;
  g_tail = 0;
  g_depth = 0;
  irq_restore(saved);
  return dropped;
}
