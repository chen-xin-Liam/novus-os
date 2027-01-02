#ifndef NOVUS_HID_H
#define NOVUS_HID_H

#include "uefi.h"

/* A HID report descriptor parser, small enough to live in the kernel and
 * generic enough that one implementation serves every pointing device the
 * system can meet: a USB mouse on the xHCI bus, a USB touch pad, and - once
 * the I2C-HID controller answers - a laptop touchpad, which speaks exactly
 * the same descriptor language. Nothing here is specific to a vendor or a
 * model, which is the point: the boot protocol is only a fallback for devices
 * that happen to implement it. */

#define HID_MAX_FIELDS   48
#define HID_MAX_REPORTS  8

/* Contacts one report can carry. A Windows-Precision panel declares up to
 * five; ten leaves room for larger panels without growing the per-device
 * decode state by more than a few hundred bytes. */
#define HID_MAX_CONTACTS 10

typedef struct {
  UINT16 bit;          /* bit offset inside the report payload */
  UINT16 size;         /* width in bits */
  INT32  min;
  INT32  max;
  UINT8  usage;        /* usage id of the first field of this group */
  UINT8  page;         /* usage page */
  UINT8  relative;     /* input item requests relative values */
  UINT8  contact;      /* multi-contact slot, 0xFF outside a Finger collection */
} hid_field_t;

/* One contact's field positions. HID describes a touch pad either by
 * repeating a "Finger" logical collection once per contact or by declaring
 * Report Count = N inside a single one; the parser normalises both shapes
 * into this table so the decoder never has to know which one the device
 * chose. */
typedef struct {
  UINT8  valid;
  UINT16 x_bit, x_size;
  INT32  x_min, x_max;
  UINT16 y_bit, y_size;
  INT32  y_min, y_max;
  UINT16 tip_bit, tip_size;   /* tip switch: 1 while the contact is down */
  UINT16 id_bit, id_size;     /* contact identifier */
  UINT16 w_bit, w_size;       /* contact width, used to drop palms */
  INT32  w_max;               /* logical maximum of the width field */
} hid_contact_map_t;

typedef struct {
  UINT8       report_id;      /* 0 when the descriptor uses no report ids */
  UINT32      bits;           /* total payload bits of this report */
  UINT8       app_usage;      /* usage of the top-level application collection */
  UINT8       app_page;
  UINT8       mouse;          /* a Generic Desktop pointer or a Digitizer */
  UINT8       absolute;       /* X/Y are absolute rather than deltas */
  UINT32      x_range;        /* logical maximum of X when absolute */
  UINT32      y_range;        /* logical maximum of Y when absolute */
  UINT16      btn_bit;
  UINT8       btn_count;
  UINT16      x_bit;
  UINT16      x_size;
  INT32       x_min;
  INT32       x_max;
  UINT16      y_bit;
  UINT16      y_size;
  INT32       y_min;
  INT32       y_max;
  UINT16      wheel_bit;
  UINT16      wheel_size;
  INT32       wheel_min;
  INT32       wheel_max;
  UINT8       has_x;
  UINT8       has_y;
  UINT8       has_wheel;

  /* Digitizer (usage page 0x0D) side: a touch pad or touch screen. */
  UINT8       touch;
  UINT8       touch_count;    /* contact slots the report declares */
  hid_contact_map_t contact[HID_MAX_CONTACTS];
  /* Contact Count: a scalar field saying how many slots are in use this
   * report, so the decoder does not have to infer it from tip switches. */
  UINT8       has_touch_count;
  UINT16      touch_count_bit;
  UINT16      touch_count_size;

  UINTN       fields_used;
  hid_field_t fields[HID_MAX_FIELDS];
} hid_layout_t;

/* One decoded contact. x/y are in the device's logical units; the caller maps
 * them to pixels through the layout's logical range. */
typedef struct {
  INT32 x;
  INT32 y;
  UINT8 id;
  UINT8 slot;   /* index into hid_layout_t.contact, for the logical range */
  UINT8 width;
} hid_contact_t;

/* Parse one report descriptor. Returns 1 when a pointer or a touch pad was
 * identified, 0 when the descriptor parsed but describes something else, -1
 * when it could not be parsed at all. */
int hid_parse_report(const UINT8 *desc, UINT32 len, hid_layout_t *out);

/* Report length in bytes, including the report-id byte when present. */
UINT32 hid_report_bytes(const hid_layout_t *l);

/* Decode one pointer report into deltas (or absolute coordinates, see
 * l->absolute). Returns 0 when the report carried no pointer fields. */
int hid_decode_pointer(const hid_layout_t *l, const UINT8 *rep, UINT32 len,
                       INT32 *dx, INT32 *dy, INT32 *wheel, UINT8 *buttons);

/* Decode one touch report into the contacts that are down, in slot order.
 * Lifted contacts, slots past Contact Count and palm-sized contacts (width
 * close to the logical maximum) are dropped, so a return of 0 means "no
 * finger on the pad". Physical buttons sharing the report are ORed into
 * `buttons`. Returns the number of accepted contacts. */
int hid_decode_touch(const hid_layout_t *l, const UINT8 *rep, UINT32 len,
                     hid_contact_t *out, UINT32 max, UINT8 *buttons);

/* Contacts the palm filter dropped since boot, for the log. */
UINT32 hid_palm_rejects(void);

/* Classify a Digitizer application collection. Touch Screen (usage 0x04)
 * and Multiple Point Digitizer (0x0C) are panels the user touches directly;
 * Touch Pad (0x05) and a bare Digitizer collection stay touch pads. Values
 * match ND_TOUCH_KIND_* in graphics/nd_touch.h. */
#define HID_TOUCH_KIND_NONE   0u
#define HID_TOUCH_KIND_PAD    1u
#define HID_TOUCH_KIND_SCREEN 2u
UINT8 hid_touch_kind(const hid_layout_t *l);

/* Descriptor and decode checks against a canned Precision-Touchpad descriptor
 * and canned reports. Runs at boot, before any device is touched. */
void hid_selftest(void);

#endif /* NOVUS_HID_H */
