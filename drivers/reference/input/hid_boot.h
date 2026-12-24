/**
 * Novus OS - USB HID boot report decoder and descriptor walker.
 *
 * Produces the same Novus nd_event_t stream as the PS/2 keyboard and mouse
 * decoders, so GUI input handling does not depend on the transport.
 */

#ifndef NOVUS_REF_HID_BOOT_H
#define NOVUS_REF_HID_BOOT_H

#include "ref_io.h"
#include "nd_input.h"

#define REF_HID_MAX_FIELDS 32u
#define REF_HID_STACK_DEPTH 4u

#define REF_HID_PAGE_GENERIC 0x01u
#define REF_HID_PAGE_KEYBOARD 0x07u

typedef struct {
  UINT16 usage_page;
  UINT16 usage;
  UINT8  bits;
  UINT8  count;
  UINT8  report_id;
  INT32  logical_min;
  INT32  logical_max;
} ref_hid_field_t;

typedef struct {
  ref_hid_field_t fields[REF_HID_MAX_FIELDS];
  UINT32          field_count;
  UINT8           report_id;
  UINT8           kbd_mods;
  UINT8           kbd_prev[6];
  UINT8           kbd_pending[6];
  UINT8           kbd_pending_len;
  UINT8           mouse_buttons;
  BOOLEAN         keyboard;
  BOOLEAN         mouse;
  BOOLEAN         overflow;
} ref_hid_t;

VOID ref_hid_init(ref_hid_t *h);
/* Parse a HID class report descriptor; original item walker, no table copy. */
ref_status_t ref_hid_parse_descriptor(ref_hid_t *h, const UINT8 *desc,
                                      UINT32 length);
BOOLEAN      ref_hid_keyboard_report(ref_hid_t *h, const UINT8 *report,
                                     UINT32 length, nd_event_t *out);
BOOLEAN      ref_hid_mouse_report(ref_hid_t *h, const UINT8 *report,
                                  UINT32 length, nd_event_t *out);

#endif /* NOVUS_REF_HID_BOOT_H */
