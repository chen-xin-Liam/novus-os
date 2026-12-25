/* Host-side checks for drivers/usb/xhci/xhci_fields.h.
 *
 * These are the three fields the driver used to write from a constant: the
 * scratchpad count (HCSPARAMS2 packs it in two pieces), the stride between
 * contexts inside the input context (CSZ, 32 or 64 bytes), and the Interval
 * field of an interrupt endpoint (exponent of microframes for HS/SS, but a
 * millisecond bInterval for FS/LS). All three are pure arithmetic, so they can
 * be pinned here instead of waiting for a laptop to refuse to enumerate. */
#include "xhci_fields.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
  unsigned n;

  /* Max Scratchpad Buffers are split: Hi in [25:21], Lo in [31:27]. Every
   * 10-bit value must survive the round trip, including both ends. */
  for (n = 0; n < 1024; n++) {
    unsigned hcs2 = ((n & 31u) << 27) | ((n >> 5) << 21) | 0x040001f0u;
    assert(xhci_scratch_count(hcs2) == n);
  }
  assert(xhci_scratch_count(0u) == 0u);

  /* Context N starts at (N + 1) * CSZ: DCI 0 is the slot context, which sits
   * one stride after the 32-byte control context on a 64-byte controller. */
  assert(xhci_input_offset(32, 0) == 32);
  assert(xhci_input_offset(32, 1) == 64);
  assert(xhci_input_offset(32, 3) == 128);
  assert(xhci_input_offset(64, 0) == 64);
  assert(xhci_input_offset(64, 1) == 128);
  assert(xhci_input_offset(64, 3) == 256);

  /* Low/full speed: bInterval is already in (milli)frames, converted to the
   * log2(microframes) exponent the endpoint context wants, floor of 3. */
  assert(xhci_interrupt_dw0(1, 0) == 0x30000);
  assert(xhci_interrupt_dw0(1, 1) == 0x30000);
  assert(xhci_interrupt_dw0(2, 8) == 0x60000);
  assert(xhci_interrupt_dw0(2, 10) == 0x60000);
  /* High/super speed: one-based exponent, 0 stays 0, and the field is five
   * bits wide so anything above 15 has to clamp rather than wrap. */
  assert(xhci_interrupt_dw0(3, 4) == 0x30000);
  assert(xhci_interrupt_dw0(4, 16) == 0xf0000);
  assert(xhci_interrupt_dw0(4, 32) == 0xf0000);
  assert(xhci_interrupt_dw0(4, 0) == 0x00000);

  puts("xHCI fields: passed");
  return 0;
}
