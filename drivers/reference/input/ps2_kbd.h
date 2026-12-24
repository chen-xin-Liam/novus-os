/**
 * Novus OS - PS/2 keyboard decoder (Set 1) producing Novus nd_event_t.
 */

#ifndef NOVUS_REF_PS2_KBD_H
#define NOVUS_REF_PS2_KBD_H

#include "ps2_ctrl.h"
#include "nd_input.h"

#define REF_KBD_LED_SCROLL 0x01u
#define REF_KBD_LED_NUM 0x02u
#define REF_KBD_LED_CAPS 0x04u

typedef struct {
  ref_ps2_ctrl_t *ctrl;
  UINT8           mods;
  UINT8           leds;
  UINT8           prefix;
  UINT8           prev;
  UINT8           pause_bytes;
  UINT32          key_ticks;
  BOOLEAN         break_next;
} ref_ps2_kbd_t;

VOID ref_ps2_kbd_init(ref_ps2_kbd_t *k, ref_ps2_ctrl_t *ctrl);
/* Decode queued bytes; returns 1 if *out holds a Novus key event. */
BOOLEAN ref_ps2_kbd_poll(ref_ps2_kbd_t *k, nd_event_t *out);
/* Push the current LED state to the keyboard. */
ref_status_t ref_ps2_kbd_sync_leds(ref_ps2_kbd_t *k);

#endif /* NOVUS_REF_PS2_KBD_H */
