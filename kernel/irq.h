#ifndef NOVUS_IRQ_H
#define NOVUS_IRQ_H

#include <stddef.h>
#include "uefi.h"

#define IRQ_FIRST_VECTOR 33u
#define IRQ_LAST_VECTOR 254u
#define IRQ_SPURIOUS_VECTOR 255u
#define IRQ_MAX_LINES 256u
#define IRQ_LOW 1u
#define IRQ_LEVEL 2u

typedef void (*irq_handler_t)(void *ctx);

typedef struct {
  UINT32 gsi;
  UINT32 vector;
  UINT32 flags;
  UINT32 handlers;
  UINT64 count;
  UINT64 unhandled;
  const char *name;
} irq_info_t;

/* Interrupt state is reached through a pair of macros so that a host test
 * can substitute them. `cli`/`sti` are ring-0 only: a suite that links
 * kernel/heap.c into a normal process traps with STATUS_PRIVILEGED_INSTRUCTION
 * the first time kmalloc() takes the heap lock, which is why the memory
 * self test could never run on a desktop. A host build defines these two
 * before including the driver. */
#ifndef IRQ_SAVE
#define IRQ_SAVE()                                                             \
  ({                                                                           \
    UINT64 irq_flags_;                                                         \
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(irq_flags_) : : "memory");   \
    irq_flags_;                                                                \
  })
#endif

#ifndef IRQ_RESTORE
#define IRQ_RESTORE(flags)                                                     \
  do {                                                                         \
    if (((flags) & 0x200u) != 0u) {                                            \
      __asm__ volatile("sti" : : : "memory");                                  \
    }                                                                          \
  } while (0)
#endif

static inline UINT64 irq_save(void) { return IRQ_SAVE(); }

static inline void irq_restore(UINT64 flags) { IRQ_RESTORE(flags); }

void irq_init(UINT64 mmap, UINT64 size, UINT64 stride);
int irq_register(UINT32 line, UINT32 flags, irq_handler_t handler,
                 void *ctx, const char *name);
int irq_unregister(UINT32 line, irq_handler_t handler, void *ctx);
int irq_query(UINT32 line, irq_info_t *out);
void irq_dispatch(UINT32 vector);

/* Message-signalled interrupts.
 *
 * An MSI/MSI-X vector is delivered directly by the PCIe root complex:
 * there is no IOAPIC pin and therefore no GSI to route. A driver asks for
 * a vector with irq_msi_register(), programs the returned number into the
 * device's MSI message, and the normal IRQ dispatch calls the handler.
 * Returns 0 and writes the vector on success, -1 when none is available. */
int irq_msi_register(UINT32 *vector_out, irq_handler_t handler, void *ctx,
                     const char *name);
/* Install the device-side stop callback before enabling MSI delivery. */
int irq_msi_set_mask(UINT32 vector, irq_handler_t mask);
int irq_msi_unregister(UINT32 vector);
UINT32 irq_msi_count(void);

#endif

/* ---------------------------------------------------------------------------
 * Interrupt accounting (acceptance 0059, 0060 and 0337).
 *
 * This block deliberately sits outside the NOVUS_IRQ_H guard. The host self
 * test (scripts/irq-selftest.c) shadows the whole header - it defines
 * NOVUS_IRQ_H before including kernel/irq.c and copies the declarations it
 * needs, because the inline irq_save()/irq_restore() above cannot run in a
 * user space process. The accounting surface is the part kernel/irq.c itself
 * compiles against, so it has to be visible to the kernel build and to the
 * test build alike.
 * ------------------------------------------------------------------------ */
#ifndef NOVUS_IRQ_ACCOUNTING
#define NOVUS_IRQ_ACCOUNTING

#include "uefi.h"

/* Unclaimed arrivals on one line in a row before the line counts as an
 * interrupt storm. No device needs more than a couple of interrupts to
 * reach its driver, so a line that runs this long without a handler taking
 * the interrupt is not servicing it at all (acceptance 0060: no interrupt
 * storm; 0337: an abnormal interrupt rate must not lock the machine up). */
#define IRQ_STORM_THRESHOLD 4096u

/* Per-vector dispatch budget per 10 ms timer window. */
#define IRQ_STORM_RATE_WARN 1024u

/* Public summary of the controller's bookkeeping. This is the evidence for
 * acceptance 0059 (registration and unregistration pair up), 0060 (no
 * interrupt is lost and none runs away) and 0337 (a storm is counted and
 * stopped).
 *
 * The leak count covers both kinds of registration: a wired line handler and
 * a message-signalled interrupt. An MSI that is registered and never
 * unregistered is just as much a leak as a line handler that is, and while
 * the two were counted apart an MSI driver could leak a vector without the
 * count ever moving. */
typedef struct {
  UINT32 registered;
  UINT32 unregistered;
  INT32 leak;
  UINT32 handlers;
  UINT32 vectors_used;
  UINT32 vectors_free;
  UINT64 dispatches;
  UINT64 unhandled;
  UINT32 storms;
  /* MSI registrations, counted apart from the wired lines so a report can
   * tell "a line was registered twice" from "an MSI was never released".
   * They are part of the leak count above. */
  UINT32 msi_registered;
  UINT32 msi_unregistered;
  UINT32 msi_live;
  /* Arrivals that were dropped without reaching a handler: the line was
   * already masked by the storm guard. */
  UINT64 lost;
  /* Arrivals that did reach a handler. dispatches == delivered + unhandled
   * + lost, which is how "no interrupt is lost" is checked. */
  UINT64 delivered;
} irq_stats_t;

/* Registrations that really installed a handler and unregistrations that
 * really removed one. A duplicate registration of the same handler and
 * context is idempotent and is not counted twice. */
UINT32 irq_registered_count(void);
UINT32 irq_unregistered_count(void);
/* registered - unregistered. Zero after a balanced sequence of driver
 * register/unregister pairs; resident drivers keep their live count. */
INT32 irq_leak_count(void);
/* Live handlers on one line (0 when the line carries none). */
int irq_line_open(UINT32 line);
/* Live handlers on every line together. */
UINT32 irq_handler_total(void);
/* Lines that ran away with unclaimed interrupts, and the number of
 * dispatches that no handler took. */
UINT32 irq_storm_count(void);
UINT32 irq_unhandled_total(void);
/* Arrivals that were dropped instead of being delivered. */
UINT64 irq_lost_total(void);
/* Arrivals that reached at least one handler. */
UINT64 irq_delivered_total(void);
/* Start a new rate window without re-enabling quarantined devices. */
void irq_tick_account(void);
/* Fill the summary above; returns 0, or -1 when out is NULL. */
int irq_stats(irq_stats_t *out);

#endif
