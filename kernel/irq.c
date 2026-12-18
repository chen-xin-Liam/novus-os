#include "kernel.h"
#include "cpu.h"
#include "irq.h"
#include "acpi.h"
#include "lapic.h"

#define IOAPIC_MAX 4u
#define IRQ_SHARED_MAX 4u
#define IOAPIC_MASK (1u << 16)

/* Vector 128 (0x80) is the WOW32 int 0x80 gate in the IDT (kernel/idt.c,
 * IDT_WOW32_VECTOR). A device IRQ routed there would enter the WOW32 gate
 * instead of a device stub, so the vector pool never hands it out. */
#define IRQ_VECTOR_WOW32 128u
/* Device vectors live in IRQ_FIRST_VECTOR..IRQ_LAST_VECTOR (33..254). One of
 * them is the WOW32 gate, so 221 vectors are available to drivers. */
#define IRQ_VECTOR_SLOTS (IRQ_LAST_VECTOR - IRQ_FIRST_VECTOR + 1u)
#define IRQ_VECTOR_USABLE (IRQ_VECTOR_SLOTS - 1u)

typedef struct {
  UINT32 base;
  UINT32 first;
  UINT32 pins;
} ioapic_t;

typedef struct {
  irq_handler_t fn;
  void *ctx;
  const char *name;
} irq_action_t;

typedef struct {
  UINT32 vector;
  UINT32 flags;
  UINT32 storm;
  UINT32 stormed;
  UINT64 count;
  UINT64 unhandled;
  irq_action_t action[IRQ_SHARED_MAX];
} irq_line_t;

static ioapic_t g_ioapic[IOAPIC_MAX];
static UINT32 g_ioapic_count;
static irq_line_t g_lines[IRQ_MAX_LINES];
static UINT32 g_isa_gsi[16];
static UINT16 g_isa_flags[16];
static UINT32 g_vector_gsi[256];
static UINT32 g_next_vector = IRQ_FIRST_VECTOR;
static UINT32 g_destination;
static int g_ready;

/* Device vector pool. A vector a line gives up when its last handler goes
 * away is parked here and handed out again before a fresh number is burned:
 * the pool only holds IRQ_VECTOR_USABLE entries, and a driver that comes and
 * goes (a controller re-probed, a device removed at runtime) must not eat
 * the whole vector space (acceptance 0059). */
static UINT32 g_vector_pool[IRQ_VECTOR_SLOTS];
static UINT32 g_vector_pool_count;
static UINT8 g_vector_used[256];
/* Which line released a vector, kept as gsi + 1 so that zero means "never
 * owned". An interrupt that arrives for a vector whose line went away is
 * still that line's arrival: counting it keeps the unhandled and storm
 * evidence of a device that keeps asserting after its driver left
 * (acceptance 0060). Cleared as soon as the vector is handed to a new
 * line. */
static UINT32 g_vector_owner[256];

/* Registration pairing (acceptance 0059). Every action that is really
 * installed bumps the first counter, every action that is really removed
 * bumps the second one. Their difference is what a driver leaks. */
static UINT32 g_registered;
static UINT32 g_unregistered;
/* The same pairing for message-signalled interrupts. An MSI is a
 * registration like any other: leaving it installed leaks a vector. */
static UINT32 g_msi_registered;
static UINT32 g_msi_unregistered;
/* Interrupt traffic (acceptance 0060, 0337). */
static UINT64 g_dispatches;
static UINT64 g_delivered;
static UINT64 g_unhandled_total;
static UINT64 g_lost_total;
static UINT32 g_storm_count;
static UINT32 g_orphan_streak;

/* MSI vectors have no IOAPIC route. Stop them at the device instead. */
static irq_action_t g_msi[256];
static irq_handler_t g_mask_msi[256];
static UINT32 g_msi_live;
static UINT32 g_arrivals[256];
static UINT8 g_masked[256];

static void start_window(UINT32 vector) {
  g_arrivals[vector] = 0;
  g_masked[vector] = 0;
}

static int parse_madt(const acpi_table_t *madt) {
  UINT32 offset;
  ioapic_t controllers[IOAPIC_MAX];
  UINT32 count = 0;
  UINT32 isa[16];
  UINT16 flags[16];

  memcpy(isa, g_isa_gsi, sizeof(isa));
  memcpy(flags, g_isa_flags, sizeof(flags));
  for (offset = 44u; offset < madt->length;) {
    const UINT8 *entry = (const UINT8 *)madt + offset;

    if (madt->length - offset < 2u || entry[1] < 2u ||
        entry[1] > madt->length - offset) {
      return 0;
    }
    if (entry[0] == 1u) {
      UINT32 base, first;

      if (entry[1] < 12u || count == IOAPIC_MAX) {
        return 0;
      }
      memcpy(&base, entry + 4, 4);
      memcpy(&first, entry + 8, 4);
      if (base == 0u || (base & 0xFFFu) != 0u || first >= IRQ_MAX_LINES) {
        return 0;
      }
      controllers[count].base = base;
      controllers[count].first = first;
      controllers[count].pins = 0;
      count++;
    } else if (entry[0] == 2u) {
      UINT32 gsi;
      UINT16 attr;

      if (entry[1] < 10u) {
        return 0;
      }
      memcpy(&gsi, entry + 4, 4);
      memcpy(&attr, entry + 8, 2);
      if (entry[2] == 0u && entry[3] < 16u) {
        if (gsi >= IRQ_MAX_LINES || (attr & 3u) == 2u ||
            ((attr >> 2) & 3u) == 2u || (attr & ~15u) != 0u) {
          return 0;
        }
        isa[entry[3]] = gsi;
        flags[entry[3]] = attr;
      }
    }
    offset += entry[1];
  }
  if (count == 0u) {
    return 0;
  }
  memcpy(g_ioapic, controllers, count * sizeof(controllers[0]));
  memcpy(g_isa_gsi, isa, sizeof(isa));
  memcpy(g_isa_flags, flags, sizeof(flags));
  g_ioapic_count = count;
  return 1;
}

static UINT32 ioapic_read(const ioapic_t *ctl, UINT32 reg) {
  volatile UINT32 *base = (volatile UINT32 *)(UINTN)ctl->base;

  base[0] = reg;
  return base[4];
}

static void ioapic_write(const ioapic_t *ctl, UINT32 reg, UINT32 value) {
  volatile UINT32 *base = (volatile UINT32 *)(UINTN)ctl->base;

  base[0] = reg;
  base[4] = value;
}

static ioapic_t *controller(UINT32 gsi) {
  UINT32 index;

  for (index = 0; index < g_ioapic_count; index++) {
    ioapic_t *ctl = &g_ioapic[index];

    if (gsi >= ctl->first && gsi - ctl->first < ctl->pins) {
      return ctl;
    }
  }
  return NULL;
}

static UINT32 resolve(UINT32 line, UINT32 *flags) {
  if (line < 16u) {
    UINT16 attr = g_isa_flags[line];

    if ((attr & 3u) != 0u) {
      *flags = (*flags & ~IRQ_LOW) | ((attr & 3u) == 3u ? IRQ_LOW : 0u);
    }
    if ((attr & 12u) != 0u) {
      *flags = (*flags & ~IRQ_LEVEL) | ((attr & 12u) == 12u ? IRQ_LEVEL : 0u);
    }
    return g_isa_gsi[line];
  }
  return line;
}

/* Live handlers on one line. The number is derived from the action slots
 * instead of being counted separately, so it can never drift away from what
 * a dispatch would really call (acceptance 0059: registrations and
 * unregistrations have to pair up exactly). */
static UINT32 line_handlers(const irq_line_t *entry) {
  UINT32 index;
  UINT32 total = 0;

  for (index = 0; index < IRQ_SHARED_MAX; index++) {
    total += entry->action[index].fn != NULL;
  }
  return total;
}

static void route(UINT32 gsi, int masked) {
  ioapic_t *ctl = controller(gsi);
  irq_line_t *line = &g_lines[gsi];
  UINT32 reg;
  UINT32 low;

  /* A line without a controller has no route to program. Leaving it alone
   * is what keeps a stale vector from writing into an unrelated IOAPIC
   * entry. */
  if (ctl == NULL) {
    return;
  }
  reg = 0x10u + 2u * (gsi - ctl->first);
  low = line->vector;
  if ((line->flags & IRQ_LOW) != 0u) {
    low |= 1u << 13;
  }
  if ((line->flags & IRQ_LEVEL) != 0u) {
    low |= 1u << 15;
  }
  /* Mask the live entry before changing its destination or vector.
   * The final low-word write publishes the new route and requested mask
   * state only after the high destination word has been updated. */
  ioapic_write(ctl, reg, ioapic_read(ctl, reg) | IOAPIC_MASK);
  ioapic_write(ctl, reg + 1u, g_destination << 24);
  ioapic_write(ctl, reg, low | (masked ? IOAPIC_MASK : 0u));
}

/* Hand out a device vector. A recycled vector comes first so that a driver
 * that registers and unregisters repeatedly gets the same number back
 * instead of a fresh one (acceptance 0059). */
static UINT32 vector_alloc(void) {
  UINT32 vector;

  while (g_vector_pool_count > 0u) {
    g_vector_pool_count--;
    vector = g_vector_pool[g_vector_pool_count];
    g_vector_pool[g_vector_pool_count] = 0u;
    if (g_vector_used[vector] == 0u) {
      g_vector_used[vector] = 1u;
      g_vector_owner[vector] = 0u;
      return vector;
    }
  }
  while (g_next_vector <= IRQ_LAST_VECTOR) {
    vector = g_next_vector++;
    if (vector == IRQ_VECTOR_WOW32) {
      continue; /* the WOW32 gate is not a device vector */
    }
    if (g_vector_used[vector] == 0u) {
      g_vector_used[vector] = 1u;
      g_vector_owner[vector] = 0u;
      return vector;
    }
  }
  return 0u; /* every device vector is taken */
}

/* Give a vector back so a later registration can reuse it (acceptance
 * 0059: an unregistered line must leave nothing behind). */
static void vector_release(UINT32 vector) {
  if (vector < IRQ_FIRST_VECTOR || vector > IRQ_LAST_VECTOR ||
      vector == IRQ_VECTOR_WOW32) {
    return;
  }
  if (g_vector_used[vector] == 0u) {
    return;
  }
  start_window(vector);
  g_vector_used[vector] = 0u;
  if (g_vector_pool_count < IRQ_VECTOR_SLOTS) {
    g_vector_pool[g_vector_pool_count++] = vector;
  }
}

void irq_init(UINT64 mmap, UINT64 size, UINT64 stride) {
  UINT64 saved = irq_save();
  const acpi_table_t *madt;
  UINT32 index;

  g_ready = 0;
  g_ioapic_count = 0;
  memset(g_mask_msi, 0, sizeof(g_mask_msi));
  memset(g_arrivals, 0, sizeof(g_arrivals));
  memset(g_masked, 0, sizeof(g_masked));
  memset(g_lines, 0, sizeof(g_lines));
  memset(g_isa_flags, 0, sizeof(g_isa_flags));
  memset(g_vector_pool, 0, sizeof(g_vector_pool));
  memset(g_vector_used, 0, sizeof(g_vector_used));
  memset(g_vector_owner, 0, sizeof(g_vector_owner));
  memset(g_msi, 0, sizeof(g_msi));
  g_vector_pool_count = 0;
  g_registered = 0;
  g_unregistered = 0;
  g_msi_registered = 0;
  g_msi_unregistered = 0;
  g_msi_live = 0;
  g_dispatches = 0;
  g_delivered = 0;
  g_unhandled_total = 0;
  g_lost_total = 0;
  g_storm_count = 0;
  g_orphan_streak = 0;
  for (index = 0; index < 16u; index++) {
    g_isa_gsi[index] = index;
  }
  for (index = 0; index < 256u; index++) {
    g_vector_gsi[index] = IRQ_MAX_LINES;
  }
  g_next_vector = IRQ_FIRST_VECTOR;
  io_out8(0x21u, 0xFFu);
  io_out8(0xA1u, 0xFFu);
  if (lapic_base() == 0u) {
    kputs("[IRQ] no LAPIC: device IRQs unavailable\n");
    irq_restore(saved);
    return;
  }
  lapic_write(lapic_base(), 0x350u, 1u << 16);
  g_destination = lapic_read(lapic_base(), 0x20u) >> 24;
  madt = acpi_find_table(mmap, size, stride, "APIC");
  if (madt != NULL && madt->length >= 44u && parse_madt(madt)) {
    kputs("[IRQ] ACPI MADT: IOAPIC + ISA overrides\n");
  } else {
    g_ioapic_count = 1;
    g_ioapic[0].base = 0xFEC00000u;
    g_ioapic[0].first = 0;
    kputs("[IRQ] WARN no usable MADT: QEMU fallback IOAPIC 0xFEC00000, GSI 0\n");
  }
  for (index = 0; index < g_ioapic_count; index++) {
    ioapic_t *ctl = &g_ioapic[index];
    UINT32 version = ioapic_read(ctl, 1u);
    UINT32 pin;

    ctl->pins = ((version >> 16) & 0xFFu) + 1u;
    if (version == 0xFFFFFFFFu || version == 0u || ctl->pins > 120u ||
        ctl->pins > IRQ_MAX_LINES - ctl->first) {
      ctl->pins = 0;
      continue;
    }
    for (pin = 0; pin < ctl->pins; pin++) {
      ioapic_write(ctl, 0x10u + 2u * pin, IOAPIC_MASK);
    }
    g_ready = 1;
    kputs("[IRQ] IOAPIC base=");
    kputs_hex(ctl->base);
    kputs(" gsi=");
    kputs_hex(ctl->first);
    kputs(" pins=");
    kputs_hex(ctl->pins);
    kputs("\n");
  }
  irq_restore(saved);
}

int irq_register(UINT32 line, UINT32 flags, irq_handler_t handler,
                 void *ctx, const char *name) {
  UINT64 saved = irq_save();
  UINT32 gsi = resolve(line, &flags);
  UINT32 index;
  irq_line_t *entry;
  int result = -1;

  if (!g_ready || handler == NULL || gsi >= IRQ_MAX_LINES ||
      controller(gsi) == NULL || (flags & ~(IRQ_LOW | IRQ_LEVEL)) != 0u) {
    goto done;
  }
  entry = &g_lines[gsi];
  /* A line that already carries a route keeps the trigger mode that route
   * was programmed with: asking for a different one would change the IOAPIC
   * entry under a running device, so it is refused. A line whose last
   * handler went away has no route left and takes any mode again. */
  if (entry->vector != 0u && entry->flags != flags) {
    goto done;
  }
  for (index = 0; index < IRQ_SHARED_MAX; index++) {
    if (entry->action[index].fn == handler && entry->action[index].ctx == ctx) {
      /* The same handler on the same line is already installed. Registering
       * it again is idempotent: it must not be counted a second time, or a
       * driver that registers twice and unregisters once would look like a
       * leak (acceptance 0059). */
      if (g_masked[entry->vector]) {
        start_window(entry->vector);
        route(gsi, 0);
      }
      result = (int)entry->vector;
      goto done;
    }
  }
  for (index = 0; index < IRQ_SHARED_MAX; index++) {
    if (entry->action[index].fn == NULL) {
      if (entry->vector == 0u) {
        UINT32 vector = vector_alloc();

        if (vector == 0u) {
          goto done; /* no device vector left */
        }
        entry->vector = vector;
        entry->flags = flags;
        entry->storm = 0u;
        entry->stormed = 0u;
        g_vector_gsi[vector] = gsi;
      }
      entry->action[index].ctx = ctx;
      entry->action[index].name = name;
      entry->action[index].fn = handler;
      g_registered++;
      if (!g_masked[entry->vector]) route(gsi, 0);
      result = (int)entry->vector;
      kputs("[IRQ] registered ");
      kputs(name != NULL ? name : "device");
      kputs(" line=");
      kputs_hex(line);
      kputs(" gsi=");
      kputs_hex(gsi);
      kputs(" vector=");
      kputs_hex(entry->vector);
      kputs("\n");
      break;
    }
  }
done:
  irq_restore(saved);
  return result;
}

int irq_unregister(UINT32 line, irq_handler_t handler, void *ctx) {
  UINT64 saved = irq_save();
  UINT32 flags = 0;
  UINT32 gsi = resolve(line, &flags);
  UINT32 index;
  UINT32 active = 0;
  int result = -1;

  if (gsi < IRQ_MAX_LINES && controller(gsi) != NULL) {
    for (index = 0; index < IRQ_SHARED_MAX; index++) {
      irq_action_t *action = &g_lines[gsi].action[index];

      if (action->fn == handler && action->ctx == ctx && handler != NULL) {
        memset(action, 0, sizeof(*action));
        /* Only an action that really went away counts as an
         * unregistration (acceptance 0059: the two totals have to match). */
        g_unregistered++;
        result = 0;
      }
      active += action->fn != NULL;
    }
    if (result == 0 && active == 0u && g_lines[gsi].vector != 0u) {
      /* The last handler left the line. Mask the route, drop the vector
       * and give it back to the pool: an unregistered line must leave
       * nothing behind, or the vector space runs out and a later
       * registration of the same GSI is refused for a stale reason
       * (acceptance 0059). */
      UINT32 vector = g_lines[gsi].vector;

      route(gsi, 1);
      g_vector_gsi[vector] = IRQ_MAX_LINES;
      g_vector_owner[vector] = gsi + 1u;
      g_lines[gsi].vector = 0u;
      g_lines[gsi].flags = 0u;
      g_lines[gsi].storm = 0u;
      g_lines[gsi].stormed = 0u;
      vector_release(vector);
      kputs("[IRQ] unregistered gsi=");
      kputs_hex(gsi);
      kputs(" vector=");
      kputs_hex(vector);
      kputs("\n");
    }
  }
  irq_restore(saved);
  return result;
}

int irq_query(UINT32 line, irq_info_t *out) {
  UINT64 saved = irq_save();
  UINT32 flags = 0;
  UINT32 gsi = resolve(line, &flags);
  UINT32 index;
  int result = -1;

  if (g_ready && gsi < IRQ_MAX_LINES && out != NULL && controller(gsi) != NULL) {
    irq_line_t *entry = &g_lines[gsi];

    memset(out, 0, sizeof(*out));
    out->gsi = gsi;
    out->vector = entry->vector;
    out->flags = entry->flags;
    out->count = entry->count;
    out->unhandled = entry->unhandled;
    for (index = 0; index < IRQ_SHARED_MAX; index++) {
      if (entry->action[index].fn != NULL) {
        out->handlers++;
        out->name = entry->action[index].name;
      }
    }
    result = 0;
  }
  irq_restore(saved);
  return result;
}

/* ---- message-signalled interrupts ---------------------------------------
 *
 * The handler table lives with the other controller state at the top of
 * this file, because irq_init() has to clear it: a second init pass that
 * left the old MSI handlers in place would hand a vector to a new driver
 * while the old one was still installed. */

int irq_msi_register(UINT32 *vector_out, irq_handler_t handler, void *ctx,
                     const char *name) {
  UINT64 saved = irq_save();
  UINT32 vector;
  int    result = -1;

  if (vector_out == NULL || handler == NULL) {
    irq_restore(saved);
    return -1;
  }
  vector = vector_alloc();
  if (vector == 0u) {
    irq_restore(saved);
    return -1;
  }
  g_msi[vector].fn = handler;
  g_msi[vector].ctx = ctx;
  g_msi[vector].name = name;
  g_msi_live++;
  g_msi_registered++;
  *vector_out = vector;
  result = 0;
  irq_restore(saved);
  return result;
}

int irq_msi_unregister(UINT32 vector) {
  UINT64 saved = irq_save();
  int    result = -1;

  if (vector >= IRQ_FIRST_VECTOR && vector <= IRQ_LAST_VECTOR &&
      g_msi[vector].fn != NULL) {
    g_mask_msi[vector] = NULL;
    g_msi[vector].fn = NULL;
    g_msi[vector].ctx = NULL;
    g_msi[vector].name = NULL;
    g_msi_live--;
    g_msi_unregistered++;
    vector_release(vector);
    result = 0;
  }
  irq_restore(saved);
  return result;
}

UINT32 irq_msi_count(void) { return g_msi_live; }

void irq_dispatch(UINT32 vector) {
  UINT32 gsi;

  /* The LAPIC's spurious vector has no in-service interrupt to retire,
   * so it returns before both line accounting and the EOI write below.
   * Other vectors reach the EOI path even when no registered line matches. */
  if (vector == IRQ_SPURIOUS_VECTOR) {
    return;
  }
  g_dispatches++;
  gsi = vector < 256u ? g_vector_gsi[vector] : IRQ_MAX_LINES;
  if (vector < 256u && g_vector_used[vector]) {
    /* Enforce the limit here: a high-priority flood can starve the timer. */
    if (g_masked[vector]) {
      g_lost_total++;
      goto eoi;
    }
    if (++g_arrivals[vector] > IRQ_STORM_RATE_WARN) {
      g_masked[vector] = 1;
      g_storm_count++;
      g_lost_total++;
      if (gsi < IRQ_MAX_LINES) {
        route(gsi, 1);
      } else if (g_mask_msi[vector] != NULL) {
        g_mask_msi[vector](g_msi[vector].ctx);
      }
      goto eoi;
    }
    if (g_msi[vector].fn != NULL) {
      g_delivered++;
      g_msi[vector].fn(g_msi[vector].ctx);
      goto eoi;
    }
  }
  if (gsi >= IRQ_MAX_LINES || controller(gsi) == NULL) {
    /* The vector belongs to no live line. It may still be the vector a line
     * gave up a moment ago: an interrupt that arrives after the driver left
     * is that line's arrival, and counting it keeps the evidence of a
     * device that keeps asserting (acceptance 0060). */
    UINT32 owner = vector < 256u ? g_vector_owner[vector] : 0u;

    g_unhandled_total++;
    if (owner != 0u && g_lines[owner - 1u].vector == 0u) {
      irq_line_t *entry = &g_lines[owner - 1u];

      entry->count++;
      entry->unhandled++;
      entry->storm++;
      if (entry->storm >= IRQ_STORM_THRESHOLD && entry->stormed == 0u) {
        entry->stormed = 1u;
        g_storm_count++;
      }
    } else {
      g_orphan_streak++;
      if (g_orphan_streak >= IRQ_STORM_THRESHOLD) {
        g_orphan_streak = 0u;
        g_storm_count++;
      }
    }
  } else {
    irq_line_t *entry = &g_lines[gsi];
    UINT32 index;
    UINT32 called = 0;

    entry->count++;
    for (index = 0; index < IRQ_SHARED_MAX; index++) {
      if (entry->action[index].fn != NULL) {
        entry->action[index].fn(entry->action[index].ctx);
        called++;
      }
    }
    if (called == 0u) {
      /* Nobody took this interrupt. The route is masked so a device that
       * asserts in a loop cannot flood the CPU (acceptance 0060), and the
       * unclaimed run is counted: a line that stays unclaimed past
       * IRQ_STORM_THRESHOLD is an interrupt storm and is reported as one
       * (acceptance 0337). */
      entry->unhandled++;
      g_unhandled_total++;
      entry->storm++;
      route(gsi, 1);
      if (entry->storm >= IRQ_STORM_THRESHOLD && entry->stormed == 0u) {
        entry->stormed = 1u;
        g_storm_count++;
      }
    } else {
      /* One delivery even when multiple handlers share a line. */
      g_delivered++;
      entry->storm = 0u;
      entry->stormed = 0u;
    }
  }
eoi:
  if (lapic_base() != 0u) {
    lapic_write(lapic_base(), 0xB0u, 0u);
  }
}

/* ---- public accounting (acceptance 0059, 0060, 0337) -------------------- */

UINT32 irq_registered_count(void) {
  UINT64 saved = irq_save();
  UINT32 count = g_registered + g_msi_registered;

  irq_restore(saved);
  return count;
}

UINT32 irq_unregistered_count(void) {
  UINT64 saved = irq_save();
  UINT32 count = g_unregistered + g_msi_unregistered;

  irq_restore(saved);
  return count;
}

INT32 irq_leak_count(void) {
  UINT64 saved = irq_save();
  INT32 leak = (INT32)(g_registered - g_unregistered + g_msi_live);

  irq_restore(saved);
  return leak;
}

int irq_line_open(UINT32 line) {
  UINT64 saved = irq_save();
  UINT32 flags = 0;
  UINT32 gsi = resolve(line, &flags);
  int result = 0;

  if (g_ready && gsi < IRQ_MAX_LINES && controller(gsi) != NULL) {
    result = (int)line_handlers(&g_lines[gsi]);
  }
  irq_restore(saved);
  return result;
}

UINT32 irq_handler_total(void) {
  UINT64 saved = irq_save();
  UINT32 index;
  UINT32 total = 0;

  for (index = 0; index < IRQ_MAX_LINES; index++) {
    total += line_handlers(&g_lines[index]);
  }
  total += g_msi_live;
  irq_restore(saved);
  return total;
}

UINT32 irq_storm_count(void) {
  UINT64 saved = irq_save();
  UINT32 count = g_storm_count;

  irq_restore(saved);
  return count;
}

UINT32 irq_unhandled_total(void) {
  UINT64 saved = irq_save();
  UINT32 total = g_unhandled_total > 0xFFFFFFFFu ? 0xFFFFFFFFu
                                                : (UINT32)g_unhandled_total;

  irq_restore(saved);
  return total;
}

UINT64 irq_lost_total(void) {
  UINT64 saved = irq_save();
  UINT64 total = g_lost_total;

  irq_restore(saved);
  return total;
}

UINT64 irq_delivered_total(void) {
  UINT64 saved = irq_save();
  UINT64 total = g_delivered;

  irq_restore(saved);
  return total;
}

int irq_msi_set_mask(UINT32 vector, irq_handler_t mask) {
  UINT64 saved = irq_save();
  if (vector >= 256u || !g_msi[vector].fn || !mask) {
    irq_restore(saved);
    return -1;
  }
  g_mask_msi[vector] = mask;
  irq_restore(saved);
  return 0;
}

void irq_tick_account(void) {
  UINT64 saved = irq_save();
  memset(g_arrivals, 0, sizeof(g_arrivals));
  irq_restore(saved);
}

int irq_stats(irq_stats_t *out) {
  UINT64 saved = irq_save();
  UINT32 index;
  UINT32 handlers = 0;
  UINT32 used = 0;

  if (out == NULL) {
    irq_restore(saved);
    return -1;
  }
  for (index = 0; index < IRQ_MAX_LINES; index++) {
    handlers += line_handlers(&g_lines[index]);
    if (g_lines[index].vector != 0u) {
      used++;
    }
  }
  out->registered = g_registered + g_msi_registered;
  out->unregistered = g_unregistered + g_msi_unregistered;
  out->leak = (INT32)(out->registered - out->unregistered);
  out->handlers = handlers + g_msi_live;
  used += g_msi_live;
  out->vectors_used = used;
  out->vectors_free = IRQ_VECTOR_USABLE - used;
  out->dispatches = g_dispatches;
  out->unhandled = g_unhandled_total;
  out->storms = g_storm_count;
  out->msi_registered = g_msi_registered;
  out->msi_unregistered = g_msi_unregistered;
  out->msi_live = g_msi_live;
  out->lost = g_lost_total;
  out->delivered = g_delivered;
  irq_restore(saved);
  return 0;
}
