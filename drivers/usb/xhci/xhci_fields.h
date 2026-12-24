#ifndef NOVUS_XHCI_FIELDS_H
#define NOVUS_XHCI_FIELDS_H

/* HCSPARAMS2: Max Scratchpad Buffers Hi [25:21], Lo [31:27]. */
static inline unsigned xhci_scratch_count(unsigned hcs2) {
  return (((hcs2 >> 21) & 31u) << 5) | (hcs2 >> 27);
}

/* Input Control, Slot, EP0, ... all use the controller's CSZ stride.
 * DCI zero denotes the slot here. */
static inline unsigned xhci_input_offset(unsigned stride, unsigned dci) {
  return (dci + 1u) * stride;
}

/* Endpoint DW0 Interval [23:16] is log2(microframes). FS/LS USB
 * descriptors specify milliseconds; HS/SS use a one-based exponent. */
static inline unsigned xhci_interrupt_dw0(unsigned speed, unsigned interval) {
  unsigned exp = 3u;
  if (speed <= 2u) {
    while (interval > 1u) {
      interval >>= 1;
      exp++;
    }
  } else {
    exp = interval ? interval - 1u : 0u;
    if (exp > 15u) { exp = 15u; }
  }
  return exp << 16;
}

#endif
