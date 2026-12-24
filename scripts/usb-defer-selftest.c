/**
 * Novus OS - host selftest for the xHCI deferred-completion table.
 *
 * The table parks transfer completions that landed while their owner was not
 * looking. It used to fail in two ways that both end with "the keyboard stops
 * working for the rest of the boot, and a reboot fixes it":
 *
 *   - an unplugged device's parked completions were never reclaimed (nobody
 *     comes back for them) and the slot number is recycled, so after enough
 *     plug cycles the table stayed full;
 *   - a full table made push() return silently, so every later completion of
 *     the live keyboard or mouse was dropped.
 *
 * The checks below drive the same header drivers/usb/xhci/usb.c uses. The first group
 * covers the lookup contract (it must not hand one device another's report);
 * the last group is the part that used to fail.
 */

#include "usb_defer.h"
#include <stdio.h>

static UINT32 checks;
static UINT32 failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

static usb_defer_tbl_t t;

static void reset(void) {
  UINT32 k;

  for (k = 0; k < USB_DEFER_MAX; k++) {
    t.e[k].valid = 0u;
    t.e[k].slot = 0u;
    t.e[k].dci = 0u;
    t.e[k].epid = 0u;
    t.e[k].code = 0u;
    t.e[k].resid = 0u;
  }
  t.rr = 0u;
  t.evict = 0u;
  t.stale = 0u;
}

int main(void) {
  UINT8 code = 0;
  UINT32 resid = 0;
  UINT32 i;

  /* 1. A parked completion comes back with its own code and residual. */
  reset();
  usb_defer_push(&t, 2u, 3u, 1u, 1u, 8u);
  CHECK(usb_defer_live(&t) == 1u);
  CHECK(usb_defer_take(&t, 2u, 3u, 1u, &code, &resid) == 1);
  CHECK(code == 1u && resid == 8u);
  CHECK(usb_defer_live(&t) == 0u);
  CHECK(usb_defer_take(&t, 2u, 3u, 1u, &code, &resid) == 0);

  /* 2. A different device must not be handed the entry. Slots are recycled,
   *    and a keyboard and a mouse share both DCI 3 and endpoint 1. */
  reset();
  usb_defer_push(&t, 2u, 3u, 1u, 1u, 8u);
  CHECK(usb_defer_take(&t, 3u, 3u, 1u, &code, &resid) == 0);
  CHECK(usb_defer_take(&t, 2u, 5u, 2u, &code, &resid) == 0);
  CHECK(usb_defer_live(&t) == 1u);

  /* 3. Dropping one endpoint leaves the other interfaces alone (EP0 reuse). */
  reset();
  usb_defer_push(&t, 1u, 1u, 0u, 1u, 0u);
  usb_defer_push(&t, 1u, 3u, 1u, 1u, 8u);
  usb_defer_drop(&t, 1u, 1u, 0u);
  CHECK(usb_defer_live(&t) == 1u);
  CHECK(usb_defer_take(&t, 1u, 3u, 1u, &code, &resid) == 1);

  /* 4. Releasing a device throws its entries away and counts them. */
  reset();
  usb_defer_push(&t, 5u, 3u, 1u, 1u, 8u);
  usb_defer_push(&t, 5u, 5u, 2u, 1u, 8u);
  usb_defer_push(&t, 6u, 3u, 1u, 1u, 8u);
  usb_defer_purge_slot(&t, 5u);
  CHECK(usb_defer_live(&t) == 1u);
  CHECK(t.stale == 2u);
  CHECK(usb_defer_take(&t, 6u, 3u, 1u, &code, &resid) == 1);

  /* 5. After the purge, the recycled slot belongs to the new device only:
   *    a stale completion must not masquerade as the new device's report. */
  reset();
  usb_defer_push(&t, 5u, 3u, 1u, 1u, 8u);   /* old device, never collected */
  usb_defer_purge_slot(&t, 5u);             /* xhci_dev_release() */
  usb_defer_push(&t, 5u, 3u, 1u, 1u, 0u);   /* new device, 8-byte report */
  CHECK(usb_defer_take(&t, 5u, 3u, 1u, &code, &resid) == 1);
  CHECK(code == 1u && resid == 0u);

  /* 6. A full table still accepts the next completion instead of returning
   *    silently. This is the check the old push() failed. */
  reset();
  for (i = 0; i < USB_DEFER_MAX; i++) {
    usb_defer_push(&t, (UINT8)(1u + i / 8u), (UINT8)(1u + (i % 8u) * 2u),
                   (UINT8)(1u + i % 8u), 1u, 8u);
  }
  CHECK(usb_defer_live(&t) == USB_DEFER_MAX);
  usb_defer_push(&t, 9u, 3u, 1u, 1u, 0u);
  CHECK(usb_defer_live(&t) == USB_DEFER_MAX);
  CHECK(t.evict == 1u);
  CHECK(usb_defer_take(&t, 9u, 3u, 1u, &code, &resid) == 1);
  CHECK(code == 1u && resid == 0u);

  /* 7. With the table full, a fresh completion of an endpoint that already
   *    has one parked replaces it: the newest report wins, nothing of the
   *    other devices is disturbed. */
  reset();
  for (i = 0; i < USB_DEFER_MAX; i++) {
    usb_defer_push(&t, (UINT8)(1u + i / 8u), (UINT8)(1u + (i % 8u) * 2u),
                   (UINT8)(1u + i % 8u), 1u, 8u);
  }
  usb_defer_push(&t, 1u, 3u, 2u, 1u, 4u);
  usb_defer_push(&t, 1u, 3u, 2u, 1u, 0u);
  CHECK(usb_defer_live(&t) == USB_DEFER_MAX);
  CHECK(usb_defer_take(&t, 1u, 3u, 2u, &code, &resid) == 1);
  CHECK(code == 1u && resid == 0u);
  /* The neighbours parked beside it are still there. */
  CHECK(usb_defer_take(&t, 1u, 1u, 1u, &code, &resid) == 1);
  CHECK(usb_defer_take(&t, 1u, 5u, 3u, &code, &resid) == 1);
  CHECK(usb_defer_take(&t, 2u, 15u, 8u, &code, &resid) == 1);

  /* 8. Many plug cycles cannot accumulate anything: release always empties
   *    the slot, so the table returns to its starting state every time. */
  reset();
  for (i = 0; i < 64u; i++) {
    UINT8 slot = (UINT8)(1u + (i % 4u));

    usb_defer_push(&t, slot, 3u, 1u, 1u, 8u);
    usb_defer_push(&t, slot, 1u, 0u, 1u, 0u);
    usb_defer_purge_slot(&t, slot);
  }
  CHECK(usb_defer_live(&t) == 0u);
  CHECK(t.stale == 128u);

  printf("[USB-DEFER-TEST] %u checks, %u failures\n", checks, failures);
  return failures == 0u ? 0 : 1;
}
