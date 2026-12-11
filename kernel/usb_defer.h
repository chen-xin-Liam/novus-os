/**
 * Novus OS - xHCI deferred transfer completions.
 *
 * The event ring is shared by every endpoint of every device, and it is
 * drained from paths that may not be the owner of the endpoint the event
 * belongs to (a disk read draining the ring while a keyboard report lands, or
 * one HID interface looking at another's completion). Such a completion is
 * parked here, keyed by device slot + doorbell DCI + endpoint number, and the
 * owner picks it up on its next poll.
 *
 * The table lives in a header with the state passed in so the host selftest can
 * drive it without a controller; kernel/usb.c keeps one static instance.
 *
 * Two failure modes used to make the table a one-way door, both fixed here:
 *
 *  1. Entries were only ever reclaimed by an owner that came back for them. A
 *     device that was unplugged never comes back, so each removal left its
 *     parked completions behind for good. Slots are recycled, so after enough
 *     hot-plug cycles the table stayed full; every later push then returned
 *     silently and the completions of the *live* keyboard or mouse were lost.
 *     xhci_dev_release() now purges the slot before it is handed back.
 *
 *  2. A full table refused new completions. Replacing the parked completion of
 *     the same endpoint (the newest state of an input device is the one that
 *     matters) and, failing that, evicting the longest-parked entry keeps a
 *     full table from breaking input.
 */

#ifndef NOVUS_USB_DEFER_H
#define NOVUS_USB_DEFER_H

#include "uefi.h"

#define USB_DEFER_MAX 32u

typedef struct {
  UINT8  slot;    /* device slot: (dci, epid) alone is not unique - a keyboard
                  * and a mouse both use endpoint 1 IN, so the pair matched two
                  * different devices and one stole the other's report */
  UINT8  dci;     /* doorbell DCI - primary key for lookup */
  UINT8  epid;    /* USB endpoint number: must match device->hid_in_num for a
                  * valid deferred entry. Prevents cross-talk between HID
                  * interfaces on a shared xHCI event ring. */
  UINT8  code;
  UINT32 resid;
  UINT8  valid;
} usb_defer_t;

typedef struct {
  usb_defer_t e[USB_DEFER_MAX];
  UINT32      rr;     /* round-robin victim chosen when the table is full */
  UINT32      evict;  /* completions that had to displace a parked one */
  UINT32      stale;  /* entries thrown away with their device */
} usb_defer_tbl_t;

static inline void usb_defer_store(usb_defer_t *slot_e, UINT8 slot, UINT8 dci,
                                   UINT8 epid, UINT8 code, UINT32 resid) {
  slot_e->slot = slot;
  slot_e->dci = dci;
  slot_e->epid = epid;
  slot_e->code = code;
  slot_e->resid = resid;
  slot_e->valid = 1u;
}

/* Park a transfer completion that arrived on an endpoint nobody is waiting on
 * right now; its owner reclaims it later keyed by slot + dci + epid.
 *
 * Both endpoint fields must match for a successful reclaim: dci identifies
 * WHICH endpoint the event belongs to (the doorbell target), and epid
 * identifies THE SAME ENDPOINT from the USB perspective (the raw endpoint
 * number). Storing both prevents one HID interface's deferred report from
 * being incorrectly claimed by another interface that happens to share a DCI
 * collision on a prior enumeration round, and from the race described in the
 * HID cross-talk bug where ep-A steals ep-B's event from the ring. */
static inline void usb_defer_push(usb_defer_tbl_t *t, UINT8 slot, UINT8 dci,
                                  UINT8 epid, UINT8 code, UINT32 resid) {
  UINT32 k;

  for (k = 0; k < USB_DEFER_MAX; k++) {
    if (t->e[k].valid == 0u) {
      usb_defer_store(&t->e[k], slot, dci, epid, code, resid);
      return;
    }
  }
  /* Full: the newest completion of an endpoint supersedes its parked one. An
   * input device's report is a state, not a message, so keeping the latest is
   * what its owner would have wanted anyway. */
  for (k = 0; k < USB_DEFER_MAX; k++) {
    if (t->e[k].slot == slot && t->e[k].dci == dci && t->e[k].epid == epid) {
      usb_defer_store(&t->e[k], slot, dci, epid, code, resid);
      t->evict++;
      return;
    }
  }
  /* Otherwise displace whatever has been parked longest, round robin. Dropping
   * the newcomer instead is what used to kill input for the rest of the boot. */
  k = t->rr % USB_DEFER_MAX;
  t->rr = (k + 1u) % USB_DEFER_MAX;
  t->evict++;
  usb_defer_store(&t->e[k], slot, dci, epid, code, resid);
}

/* Reclaim a previously parked transfer for one endpoint. Returns 1 on success;
 * 0 if no matching entry was found. */
static inline int usb_defer_take(usb_defer_tbl_t *t, UINT8 slot, UINT8 dci,
                                 UINT8 epid, UINT8 *code_out,
                                 UINT32 *resid_out) {
  UINT32 k;

  for (k = 0; k < USB_DEFER_MAX; k++) {
    if (t->e[k].valid != 0u && t->e[k].slot == slot &&
        t->e[k].dci == dci && t->e[k].epid == epid) {
      *code_out = t->e[k].code;
      *resid_out = t->e[k].resid;
      t->e[k].valid = 0u;
      return 1;
    }
  }
  return 0;
}

/* Throw away anything parked for one endpoint. Called before a fresh control
 * TD is published: a completion left behind by the previous attempt must not
 * be mistaken for the answer to the new request. */
static inline void usb_defer_drop(usb_defer_tbl_t *t, UINT8 slot, UINT8 dci,
                                  UINT8 epid) {
  UINT32 k;

  for (k = 0; k < USB_DEFER_MAX; k++) {
    if (t->e[k].valid != 0u && t->e[k].slot == slot &&
        t->e[k].dci == dci && t->e[k].epid == epid) {
      t->e[k].valid = 0u;
    }
  }
}

/* Forget every completion parked for a device slot. Called when the slot is
 * released: nothing will ever come back for those entries, and the slot number
 * will be handed to the next device that enumerates. */
static inline void usb_defer_purge_slot(usb_defer_tbl_t *t, UINT8 slot) {
  UINT32 k;

  for (k = 0; k < USB_DEFER_MAX; k++) {
    if (t->e[k].valid != 0u && t->e[k].slot == slot) {
      t->e[k].valid = 0u;
      t->stale++;
    }
  }
}

/* Number of parked completions; diagnostics and the host selftest. */
static inline UINT32 usb_defer_live(const usb_defer_tbl_t *t) {
  UINT32 k, n = 0;

  for (k = 0; k < USB_DEFER_MAX; k++) {
    if (t->e[k].valid != 0u) {
      n++;
    }
  }
  return n;
}

#endif /* NOVUS_USB_DEFER_H */
