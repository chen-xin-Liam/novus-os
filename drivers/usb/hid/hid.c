/**
 * Novus OS - generic HID report descriptor parser.
 *
 * One parser for every pointing device: USB mice, USB touch pads and, through
 * the I2C-HID path, laptop touchpads. The descriptor is a small stack
 * language (global items set state, local items describe the next main item);
 * this reads it the way the HID spec defines it instead of assuming a fixed
 * layout, so a device that reports relative deltas, absolute coordinates,
 * extra buttons, a wheel or five simultaneous fingers all land on the same
 * decoder.
 *
 * Item prefix layout (HID 1.11, 6.2.2.2): bits 7..4 tag, bits 3..2 type,
 * bits 1..0 size, where type 0 is a main item (Input/Output/Collection),
 * type 1 is global and type 2 is local. Getting that mapping backwards is
 * the single mistake that makes every descriptor parse as empty.
 */

#include "hid.h"
#include "kernel.h"
#include <stddef.h>

/* Usage pages and usages this file cares about. */
#define HID_PAGE_GENERIC 0x01u
#define HID_PAGE_BUTTON  0x09u
#define HID_PAGE_DIGITIZER 0x0Du

#define HID_USAGE_POINTER 0x01u
#define HID_USAGE_MOUSE   0x02u
#define HID_USAGE_KEYBOARD 0x06u
#define HID_USAGE_FINGER  0x22u
#define HID_USAGE_X       0x30u
#define HID_USAGE_Y       0x31u
#define HID_USAGE_WHEEL   0x38u
#define HID_USAGE_TIP_SWITCH 0x42u
#define HID_USAGE_CONFIDENCE 0x47u
#define HID_USAGE_WIDTH      0x48u
#define HID_USAGE_CONTACT_ID 0x51u
#define HID_USAGE_CONTACT_COUNT 0x54u

#define HID_MAX_USAGES 8
#define HID_MAX_NEST   8

/* Physical HID devices (gaming mice, touchpads, composite keyboards that also
 * expose a Consumer page) use the HID 1.11 Push (0xA4) and Pop (0xB4) items to
 * save and restore the whole global state around a nested block: switch to
 * the Consumer page for a volume field, then pop back to Generic Desktop for
 * the wheel, for example. QEMU's canned descriptors never emit Push/Pop, so
 * a parser that ignores them passes every emulated test and then assigns the
 * wrong bit offsets and sizes on real hardware - the mouse jitters or does
 * not move at all. A fixed-depth stack keeps the parser allocation-free and
 * lets a malformed descriptor be ignored instead of writing out of bounds. */
#define HID_MAX_PUSH 8

/* Contacts the palm filter dropped. Width is reported in the panel's own
 * units; the rule only fires when the logical maximum is fine enough to make
 * "three quarters of the maximum" a meaningful size. */
static UINT32 g_palm_rejects;

typedef struct {
  UINT32 usage_page;
  INT32  logical_min;
  INT32  logical_max;
  UINT32 report_size;
  UINT32 report_count;
  UINT8  report_id;
} hid_global_t;

static UINT32 item_value(const UINT8 *data, UINT32 size) {
  UINT32 value = 0;

  if (size > 4u) {
    size = 4u;
  }
  memcpy(&value, data, size);
  return value;
}

static INT32 item_signed(const UINT8 *data, UINT32 size) {
  UINT32 value = item_value(data, size);
  INT32  signed_value = (INT32)value;

  if (size == 1u && (value & 0x80u) != 0u) {
    signed_value = (INT32)(value | 0xFFFFFF00u);
  } else if (size == 2u && (value & 0x8000u) != 0u) {
    signed_value = (INT32)(value | 0xFFFF0000u);
  }
  return signed_value;
}

static void add_field(hid_layout_t *out, UINT32 bit, UINT32 size, INT32 min,
                      INT32 max, UINT8 page, UINT8 usage, UINT8 relative,
                      UINT8 contact) {
  hid_field_t *f;

  if (out->fields_used >= HID_MAX_FIELDS) {
    return;
  }
  f = &out->fields[out->fields_used++];
  f->bit = (UINT16)bit;
  f->size = (UINT16)size;
  f->min = min;
  f->max = max;
  f->page = page;
  f->usage = usage;
  f->relative = relative;
  f->contact = contact;
}

/* A Digitizer report names one contact either by opening a "Finger" logical
 * collection per contact, or by declaring Report Count = N inside a single
 * one. Both come out here as a slot index, so the decoder only ever indexes
 * a table. */
static void contact_field(hid_layout_t *out, UINT8 slot, UINT32 bit,
                          UINT32 size, INT32 min, INT32 max, UINT8 usage) {
  hid_contact_map_t *c;

  if (slot >= HID_MAX_CONTACTS) {
    return;
  }
  c = &out->contact[slot];
  if (usage == HID_USAGE_X) {
    c->x_bit = (UINT16)bit;
    c->x_size = (UINT16)size;
    c->x_min = min;
    c->x_max = max;
  } else if (usage == HID_USAGE_Y) {
    c->y_bit = (UINT16)bit;
    c->y_size = (UINT16)size;
    c->y_min = min;
    c->y_max = max;
  } else if (usage == HID_USAGE_TIP_SWITCH) {
    c->tip_bit = (UINT16)bit;
    c->tip_size = (UINT16)size;
  } else if (usage == HID_USAGE_CONTACT_ID) {
    c->id_bit = (UINT16)bit;
    c->id_size = (UINT16)size;
  } else if (usage == HID_USAGE_WIDTH) {
    c->w_bit = (UINT16)bit;
    c->w_size = (UINT16)size;
    c->w_max = max;
  } else {
    return;
  }
  if (c->x_size != 0u && c->y_size != 0u) {
    c->valid = 1u;
  }
  if ((UINT32)slot + 1u > out->touch_count) {
    out->touch_count = (UINT8)(slot + 1u);
  }
}

int hid_parse_report(const UINT8 *desc, UINT32 len, hid_layout_t *out) {
  hid_global_t g;
  /* Saved copies of g for Push/Pop. The six fields in hid_global_t are
   * exactly the globals the spec says Push saves: usage page, logical
   * minimum/maximum, report size, report id and report count. A fixed array
   * keeps the parser libc-free and the depth counter makes both overflow
   * (too many Pushes) and underflow (an unmatched Pop) harmless. */
  hid_global_t push_stack[HID_MAX_PUSH];
  UINT32 push_depth = 0;
  UINT32 report_bits[HID_MAX_REPORTS];
  UINT8  usage_list[HID_MAX_USAGES];
  UINT32 usage_count = 0;
  UINT8  usage_min = 0;
  UINT8  usage_min_set = 0;
  UINT8  app_page = 0;
  UINT8  app_usage = 0;
  UINT8  ptr_rid = 0;
  UINT8  ptr_rid_set = 0;
  UINT8  slot = 0xFFu;
  UINT8  slot_stack[HID_MAX_NEST];
  UINT32 depth = 0;
  UINT8  finger_next = 0;
  UINT32 pos = 0;
  UINT32 i;

  if (desc == NULL || out == NULL || len < 4u) {
    return -1;
  }
  memset(out, 0, sizeof(*out));
  memset(&g, 0, sizeof(g));
  memset(push_stack, 0, sizeof(push_stack));
  for (i = 0; i < HID_MAX_REPORTS; i++) {
    report_bits[i] = 0;
  }
  for (i = 0; i < HID_MAX_NEST; i++) {
    slot_stack[i] = 0xFFu;
  }

  while (pos < len) {
    UINT8        prefix = desc[pos];
    UINT32       size;
    UINT32       type;
    UINT32       tag;
    const UINT8 *data;

    if (prefix == 0xFEu) {          /* long item: skip it whole */
      if (pos + 3u > len) {
        break;
      }
      size = desc[pos + 1u];
      pos += 3u + size;
      continue;
    }
    size = (UINT32)(prefix & 0x03u);
    if (size == 3u) {
      size = 4u;
    }
    type = (prefix >> 2) & 0x03u;
    tag = prefix >> 4;
    /* Push (0xA4) and Pop (0xB4) decode here as type 1 (global), tags 10/11
     * and size 0 - the same path as every other global item, not the main
     * item branch below. */
    if (pos + 1u + size > len) {
      break;
    }
    data = desc + pos + 1u;
    pos += 1u + size;

    if (type == 1u) {               /* global */
      switch (tag) {
      case 0u: g.usage_page = item_value(data, size); break;
      case 1u: g.logical_min = item_signed(data, size); break;
      case 2u: g.logical_max = item_signed(data, size); break;
      case 7u: g.report_size = item_value(data, size); break;
      case 8u: g.report_id = (UINT8)item_value(data, size); break;
      case 9u: g.report_count = item_value(data, size); break;
      case 10u: /* Push (0xA4): save the globals a nested block will change.
                 * Real devices do this around a vendor page or a second
                 * report format; QEMU never does, which is why ignoring it
                 * used to pass every test and fail on hardware. A Push past
                 * the fixed stack depth is ignored, never written out. */
        if (push_depth < HID_MAX_PUSH) {
          push_stack[push_depth++] = g;
        }
        break;
      case 11u: /* Pop (0xB4): restore what the matching Push saved so the
                 * next Input/Output/Feature item sees the old page, size,
                 * count and report id again. An unmatched Pop is ignored
                 * rather than reading uninitialised state. */
        if (push_depth > 0u) {
          g = push_stack[--push_depth];
        }
        break;
      default: break;
      }
    } else if (type == 2u) {        /* local: usages for the next main item */
      if (tag == 0u) {              /* usage */
        if (usage_count < HID_MAX_USAGES) {
          usage_list[usage_count++] = (UINT8)(item_value(data, size) & 0xFFu);
        }
      } else if (tag == 1u) {       /* usage minimum */
        usage_min = (UINT8)(item_value(data, size) & 0xFFu);
        usage_min_set = 1u;
      }
      /* usage maximum (tag 2) is implied by the report count. */
    } else {                        /* main */
      if (tag == 8u) {              /* input */
        UINT32 count = g.report_count;
        UINT32 rsize = g.report_size;
        UINT32 flags = item_value(data, size);
        UINT32 index = (g.report_id < HID_MAX_REPORTS) ? g.report_id : 0u;
        UINT32 j;

        if (rsize != 0u && rsize <= 32u) {
          for (j = 0; j < count; j++) {
            UINT32 bit = report_bits[index];
            UINT8  usage;
            UINT8  relative = (UINT8)((flags >> 2) & 1u);
            UINT8  cs = 0xFFu;

            if (j < usage_count) {
              usage = usage_list[j];
            } else if (usage_min_set != 0u) {
              usage = (UINT8)(usage_min + j);
            } else if (usage_count != 0u) {
              usage = usage_list[usage_count - 1u];
            } else {
              usage = 0u;
            }
            if (slot != 0xFFu) {
              /* Inside a Finger collection: element j of a counted field is
               * contact slot+j, which is what makes "Report Count = 5" and
               * "five Finger collections" decode identically. */
              UINT32 cs32 = (UINT32)slot + j;

              if (cs32 >= HID_MAX_CONTACTS) {
                cs32 = HID_MAX_CONTACTS - 1u;
              }
              cs = (UINT8)cs32;
            }

            if (g.usage_page == HID_PAGE_BUTTON && out->btn_count == 0u) {
              out->btn_bit = (UINT16)bit;
              out->btn_count = (UINT8)(count > 8u ? 8u : count);
            }
            if (g.usage_page == HID_PAGE_GENERIC) {
              if (usage == HID_USAGE_X && out->has_x == 0u) {
                out->x_bit = (UINT16)bit;
                out->x_size = (UINT16)rsize;
                out->x_min = g.logical_min;
                out->x_max = g.logical_max;
                /* The report id in effect where X lives is the id this pointer
                 * answers on. It is not the one declared when the application
                 * collection opened: a Precision Touchpad puts REPORT_ID after
                 * the collection header. */
                ptr_rid = g.report_id;
                ptr_rid_set = 1u;
                out->has_x = 1;
              } else if (usage == HID_USAGE_Y && out->has_y == 0u) {
                out->y_bit = (UINT16)bit;
                out->y_size = (UINT16)rsize;
                out->y_min = g.logical_min;
                out->y_max = g.logical_max;
                out->has_y = 1;
              } else if (usage == HID_USAGE_WHEEL && out->has_wheel == 0u) {
                out->wheel_bit = (UINT16)bit;
                out->wheel_size = (UINT16)rsize;
                out->wheel_min = g.logical_min;
                out->wheel_max = g.logical_max;
                out->has_wheel = 1;
              }
              /* A touch pad puts X and Y on the Generic Desktop page but
               * inside its Finger collections, so the same element has to
               * land in the contact table as well as in the pointer
               * fields above. */
              if (slot != 0xFFu) {
                contact_field(out, cs, bit, rsize, g.logical_min,
                              g.logical_max, usage);
              }
            } else if (g.usage_page == HID_PAGE_DIGITIZER) {
              if (usage == HID_USAGE_CONTACT_COUNT &&
                  out->has_touch_count == 0u) {
                out->has_touch_count = 1u;
                out->touch_count_bit = (UINT16)bit;
                out->touch_count_size = (UINT16)rsize;
              } else {
                contact_field(out, cs, bit, rsize, g.logical_min,
                              g.logical_max, usage);
              }
            }
            add_field(out, bit, rsize, g.logical_min, g.logical_max,
                      (UINT8)g.usage_page, usage, relative, cs);
            report_bits[index] += rsize;
          }
        }
        usage_count = 0;
        usage_min_set = 0;
      } else if (tag == 10u) {      /* collection */
        UINT32 kind = item_value(data, size);
        UINT8  primary;

        if (usage_count != 0u) {
          primary = usage_list[0];
        } else if (usage_min_set != 0u) {
          primary = usage_min;
        } else {
          primary = 0u;
        }
        if ((kind & 0xFFu) == 1u && app_usage == 0u) {
          app_usage = primary;
          app_page = (UINT8)g.usage_page;
        }
        if (depth < HID_MAX_NEST) {
          slot_stack[depth] = slot;
        }
        depth++;
        if ((kind & 0xFFu) == 2u && g.usage_page == HID_PAGE_DIGITIZER &&
            primary == HID_USAGE_FINGER) {
          UINT8 base = (finger_next < HID_MAX_CONTACTS)
                           ? finger_next : (HID_MAX_CONTACTS - 1u);

          slot = base;
          if (finger_next < HID_MAX_CONTACTS) {
            finger_next++;
          }
          if (finger_next > out->touch_count) {
            out->touch_count = finger_next;
          }
        }
        usage_count = 0;
        usage_min_set = 0;
      } else if (tag == 12u) {      /* end collection */
        if (depth > 0u) {
          depth--;
          if (depth < HID_MAX_NEST) {
            slot = slot_stack[depth];
          }
        }
        usage_count = 0;
        usage_min_set = 0;
      } else {
        usage_count = 0;
        usage_min_set = 0;
      }
    }
  }

  out->app_usage = app_usage;
  out->app_page = app_page;
  if (ptr_rid_set != 0u) {
    out->report_id = ptr_rid;
  } else if (app_page == HID_PAGE_GENERIC) {
    /* A pointer whose X never parsed still sizes its report by the id the
     * application collection was declared under. */
    out->report_id = 0u;
  }
  if (out->report_id < HID_MAX_REPORTS) {
    out->bits = report_bits[out->report_id];
  }

  if (app_page == HID_PAGE_GENERIC &&
      (app_usage == HID_USAGE_MOUSE || app_usage == HID_USAGE_POINTER)) {
    out->mouse = 1;
  }
  if (app_page == HID_PAGE_DIGITIZER) {
    out->touch = 1;
  }
  if (out->has_x != 0u && out->has_y != 0u) {
    UINT32 k;

    if (out->touch == 0u) {
      out->mouse = 1;
    }
    out->x_range = (out->x_max > out->x_min)
                       ? (UINT32)(out->x_max - out->x_min) : 0u;
    out->y_range = (out->y_max > out->y_min)
                       ? (UINT32)(out->y_max - out->y_min) : 0u;
    out->absolute = 1;
    for (k = 0; k < out->fields_used; k++) {
      if (out->fields[k].page == HID_PAGE_GENERIC &&
          (out->fields[k].usage == HID_USAGE_X ||
           out->fields[k].usage == HID_USAGE_Y) &&
          out->fields[k].relative != 0u) {
        out->absolute = 0;
        break;
      }
    }
  }
  return (out->mouse != 0u || out->touch != 0u) ? 1 : 0;
}

UINT32 hid_report_bytes(const hid_layout_t *l) {
  UINT32 bytes;

  if (l == NULL || l->bits == 0u) {
    return 0u;
  }
  bytes = (l->bits + 7u) / 8u;
  if (l->report_id != 0u) {
    bytes++;
  }
  return bytes;
}

static UINT32 report_field(const UINT8 *rep, UINT32 len, UINT16 bit,
                           UINT16 size) {
  UINT32 value = 0;
  UINT32 i;

  for (i = 0; i < (UINT32)size; i++) {
    UINT32 at = (UINT32)bit + i;
    UINT32 byte = at / 8u;
    UINT32 shift = at % 8u;

    if (byte >= len) {
      break;
    }
    if ((rep[byte] & (1u << shift)) != 0u) {
      value |= (1u << i);
    }
  }
  return value;
}

static INT32 report_signed(const UINT8 *rep, UINT32 len, UINT16 bit,
                           UINT16 size, INT32 min) {
  UINT32 raw = report_field(rep, len, bit, size);

  if (min < 0 && size != 0u && size < 32u &&
      (raw & (1u << (size - 1u))) != 0u) {
    raw |= ~((1u << size) - 1u);
  }
  return (INT32)raw;
}

/* Byte offset of the report payload: a report-id byte is part of the
 * transfer when the descriptor declared ids. */
static UINT32 report_skip(const hid_layout_t *l, const UINT8 *rep,
                          UINT32 len) {
  if (l->report_id != 0u) {
    if (len < 1u || rep[0] != l->report_id) {
      return 0xFFFFFFFFu;
    }
    return 1u;
  }
  return 0u;
}

static UINT8 decode_buttons(const hid_layout_t *l, const UINT8 *rep,
                            UINT32 len) {
  UINT32 raw;
  UINT32 bits;
  UINT32 mask;

  if (l->btn_count == 0u) {
    return 0u;
  }
  raw = report_field(rep, len, l->btn_bit, (UINT16)l->btn_count);
  bits = (l->btn_count > 3u) ? 3u : l->btn_count;
  mask = (1u << bits) - 1u;
  return (UINT8)(raw & mask);
}

int hid_decode_pointer(const hid_layout_t *l, const UINT8 *rep, UINT32 len,
                       INT32 *dx, INT32 *dy, INT32 *wheel, UINT8 *buttons) {
  UINT32 skip;

  if (l == NULL || !l->mouse || rep == NULL) {
    return 0;
  }
  skip = report_skip(l, rep, len);
  if (skip == 0xFFFFFFFFu || len <= skip) {
    return 0;
  }
  rep += skip;
  len -= skip;

  if (dx != NULL && l->has_x != 0u) {
    *dx = report_signed(rep, len, l->x_bit, l->x_size, l->x_min);
  }
  if (dy != NULL && l->has_y != 0u) {
    *dy = report_signed(rep, len, l->y_bit, l->y_size, l->y_min);
  }
  if (wheel != NULL && l->has_wheel != 0u) {
    *wheel = report_signed(rep, len, l->wheel_bit, l->wheel_size,
                           l->wheel_min);
  }
  if (buttons != NULL) {
    *buttons = decode_buttons(l, rep, len);
  }
  return 1;
}

int hid_decode_touch(const hid_layout_t *l, const UINT8 *rep, UINT32 len,
                     hid_contact_t *out, UINT32 max, UINT8 *buttons) {
  UINT32 skip;
  UINT32 want;
  UINT32 i;
  UINT32 got = 0;

  if (l == NULL || rep == NULL || l->touch == 0u || out == NULL) {
    return 0;
  }
  skip = report_skip(l, rep, len);
  if (skip == 0xFFFFFFFFu || len <= skip) {
    return 0;
  }
  rep += skip;
  len -= skip;

  if (buttons != NULL) {
    *buttons = decode_buttons(l, rep, len);
  }
  want = l->touch_count;
  if (want > max) {
    want = max;
  }
  if (l->has_touch_count != 0u) {
    UINT32 declared = report_field(rep, len, l->touch_count_bit,
                                   l->touch_count_size);

    if (declared < want) {
      want = declared;
    }
  }
  for (i = 0; i < want; i++) {
    const hid_contact_map_t *c = &l->contact[i];
    UINT32 tip = 1u;
    UINT32 width = 0u;
    INT32  x;
    INT32  y;

    if (c->valid == 0u || c->x_size == 0u || c->y_size == 0u) {
      continue;
    }
    if (c->tip_size != 0u) {
      tip = report_field(rep, len, c->tip_bit, c->tip_size);
      if (tip == 0u) {
        continue; /* lifted: its coordinates are stale */
      }
    }
    if (c->w_size != 0u) {
      width = report_field(rep, len, c->w_bit, c->w_size);
    }
    /* Palm rejection: a contact whose width sits in the top quarter of the
     * panel's width range covers more of the pad than a fingertip does. The
     * rule only fires when the logical maximum is fine enough to be a
     * measurement rather than a "wide contact" flag. */
    if (c->w_max >= 32 && width * 4u >= (UINT32)c->w_max * 3u) {
      g_palm_rejects++;
      continue;
    }
    x = report_signed(rep, len, c->x_bit, c->x_size, c->x_min);
    y = report_signed(rep, len, c->y_bit, c->y_size, c->y_min);
    out[got].x = x;
    out[got].y = y;
    out[got].id = (c->id_size != 0u)
                      ? (UINT8)report_field(rep, len, c->id_bit, c->id_size)
                      : (UINT8)i;
    out[got].slot = (UINT8)i;
    out[got].width = (UINT8)(width > 0xFFu ? 0xFFu : width);
    got++;
  }
  return (int)got;
}

UINT32 hid_palm_rejects(void) { return g_palm_rejects; }

UINT8 hid_touch_kind(const hid_layout_t *l) {
  if (l == NULL || l->touch == 0u) {
    return HID_TOUCH_KIND_NONE;
  }
  if (l->app_page == 0x0Du) {
    if (l->app_usage == 0x04u || l->app_usage == 0x0Cu) {
      return HID_TOUCH_KIND_SCREEN;
    }
    if (l->app_usage == 0x05u) {
      return HID_TOUCH_KIND_PAD;
    }
    /* A Digitizer collection carrying Finger contacts is a direct panel in
     * the wild even when its top-level usage is the generic 0x01. */
    if (l->app_usage == 0x01u && l->touch_count > 0u) {
      return HID_TOUCH_KIND_SCREEN;
    }
  }
  return HID_TOUCH_KIND_PAD;
}

/* ---- self test ---------------------------------------------------------- */

/* The canned descriptor is the shape a Windows-Precision panel publishes:
 * a Digitizer application collection, report id 1, a Contact Count scalar,
 * two Finger logical collections (so the slot bookkeeping is exercised) and
 * three buttons sharing the same report. */
static const UINT8 ptp_desc[] = {
  0x05, 0x0D,             /* Usage Page (Digitizer) */
  0x09, 0x05,             /* Usage (Touch Pad) */
  0xA1, 0x01,             /* Collection (Application) */
  0x85, 0x01,             /*   Report ID (1) */
  0x05, 0x0D, 0x09, 0x54, /*   Usage (Contact Count) */
  0x15, 0x00, 0x25, 0x02, /*   Logical 0..2 */
  0x75, 0x08, 0x95, 0x01, /*   8 bits, 1 */
  0x81, 0x02,             /*   Input */
  /* contact 0 */
  0x09, 0x22, 0xA1, 0x02,                         /* Usage (Finger), Collection */
  0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0xFF, 0x0F,
  0x75, 0x10, 0x95, 0x01, 0x81, 0x02,             /* X 0..4095, 16 bits */
  0x09, 0x31, 0x81, 0x02,                         /* Y */
  0x05, 0x0D, 0x09, 0x42, 0x15, 0x00, 0x25, 0x01,
  0x75, 0x01, 0x95, 0x01, 0x81, 0x02,             /* Tip Switch */
  0x09, 0x47, 0x81, 0x02,                         /* Confidence */
  0x09, 0x51, 0x15, 0x00, 0x25, 0x0F, 0x75, 0x08,
  0x95, 0x01, 0x81, 0x02,                         /* Contact ID 0..15 */
  0x09, 0x48, 0x15, 0x00, 0x26, 0x64, 0x00, 0x81, 0x02, /* Width 0..100 */
  0xC0,                                           /* End Collection */
  /* contact 1 */
  0x09, 0x22, 0xA1, 0x02,
  0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0xFF, 0x0F,
  0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
  0x09, 0x31, 0x81, 0x02,
  0x05, 0x0D, 0x09, 0x42, 0x15, 0x00, 0x25, 0x01,
  0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
  0x09, 0x47, 0x81, 0x02,
  0x09, 0x51, 0x15, 0x00, 0x25, 0x0F, 0x75, 0x08,
  0x95, 0x01, 0x81, 0x02,
  0x09, 0x48, 0x15, 0x00, 0x26, 0x64, 0x00, 0x81, 0x02,
  0xC0,
  /* buttons, in the same report */
  0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
  0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
  0xC0                    /* End Collection (Application) */
};

/* One Finger collection with Report Count = 2: the other legal shape. */
static const UINT8 counted_desc[] = {
  0x05, 0x0D, 0x09, 0x05, 0xA1, 0x01,
  0x09, 0x22, 0xA1, 0x02,
  0x05, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0xFF, 0x0F,
  0x75, 0x10, 0x95, 0x02, 0x81, 0x02,   /* X x2 */
  0x09, 0x31, 0x81, 0x02,               /* Y x2 */
  0x05, 0x0D, 0x09, 0x42, 0x15, 0x00, 0x25, 0x01,
  0x75, 0x01, 0x95, 0x02, 0x81, 0x02,   /* Tip x2 */
  0xC0, 0xC0
};

static void put_bits(UINT8 *rep, UINT32 bit, UINT32 size, UINT32 value) {
  UINT32 i;

  for (i = 0; i < size; i++) {
    UINT32 at = bit + i;
    UINT8  mask = (UINT8)(1u << (at % 8u));

    if ((value & (1u << i)) != 0u) {
      rep[at / 8u] = (UINT8)(rep[at / 8u] | mask);
    } else {
      rep[at / 8u] = (UINT8)(rep[at / 8u] & (UINT8)~mask);
    }
  }
}

static void selftest_check(const char *what, int ok, UINT32 *passed,
                           UINT32 *failed) {
  if (ok != 0) {
    (*passed)++;
    return;
  }
  (*failed)++;
  kputs("[HID] selftest FAIL: ");
  kputs(what);
  kputs("\n");
}

void hid_selftest(void) {
  hid_layout_t l;
  hid_contact_t c[HID_MAX_CONTACTS];
  UINT8  rep[24];
  UINT8  buttons = 0;
  UINT32 passed = 0;
  UINT32 failed = 0;
  const hid_contact_map_t *m;
  UINT32 off;
  int    n;

  /* 1. the Precision-Touchpad descriptor parses into two contact slots */
  selftest_check("ptp parse", hid_parse_report(ptp_desc, sizeof(ptp_desc), &l) == 1,
                 &passed, &failed);
  selftest_check("ptp is touch", l.touch != 0u, &passed, &failed);
  selftest_check("ptp contacts", l.touch_count == 2u, &passed, &failed);
  selftest_check("ptp report id", l.report_id == 1u, &passed, &failed);
  selftest_check("ptp contact count", l.has_touch_count != 0u, &passed, &failed);
  selftest_check("ptp report bytes", hid_report_bytes(&l) == 15u, &passed,
                 &failed);

  /* A report-id byte sits in front of the payload, so every field the test
   * writes has to skip it the same way the decoder does. */
  off = (l.report_id != 0u) ? 8u : 0u;

  /* 2. one finger down, at (1000, 2000), id 1, width 10 */
  memset(rep, 0, sizeof(rep));
  m = &l.contact[0];
  rep[0] = 1u;
  put_bits(rep, off + l.touch_count_bit, l.touch_count_size, 1u);
  put_bits(rep, off + m->x_bit, m->x_size, 1000u);
  put_bits(rep, off + m->y_bit, m->y_size, 2000u);
  put_bits(rep, off + m->tip_bit, m->tip_size, 1u);
  put_bits(rep, off + m->id_bit, m->id_size, 1u);
  put_bits(rep, off + m->w_bit, m->w_size, 10u);
  n = hid_decode_touch(&l, rep, sizeof(rep), c, HID_MAX_CONTACTS, &buttons);
  selftest_check("one contact", n == 1, &passed, &failed);
  selftest_check("contact x", c[0].x == 1000, &passed, &failed);
  selftest_check("contact y", c[0].y == 2000, &passed, &failed);
  selftest_check("contact id", c[0].id == 1u, &passed, &failed);

  /* 3. two fingers, second one at (3000, 500) */
  {
    const hid_contact_map_t *m1 = &l.contact[1];

    put_bits(rep, off + l.touch_count_bit, l.touch_count_size, 2u);
    put_bits(rep, off + m1->x_bit, m1->x_size, 3000u);
    put_bits(rep, off + m1->y_bit, m1->y_size, 500u);
    put_bits(rep, off + m1->tip_bit, m1->tip_size, 1u);
    put_bits(rep, off + m1->id_bit, m1->id_size, 2u);
    put_bits(rep, off + m1->w_bit, m1->w_size, 8u);
    n = hid_decode_touch(&l, rep, sizeof(rep), c, HID_MAX_CONTACTS, &buttons);
    selftest_check("two contacts", n == 2, &passed, &failed);
    selftest_check("second x", c[1].x == 3000, &passed, &failed);
    selftest_check("second y", c[1].y == 500, &passed, &failed);
    selftest_check("second id", c[1].id == 2u, &passed, &failed);
  }

  /* 4. Contact Count limits the slots that are looked at */
  put_bits(rep, off + l.touch_count_bit, l.touch_count_size, 1u);
  n = hid_decode_touch(&l, rep, sizeof(rep), c, HID_MAX_CONTACTS, &buttons);
  selftest_check("count limits contacts", n == 1, &passed, &failed);

  /* 5. a lifted finger is not a contact */
  put_bits(rep, off + l.touch_count_bit, l.touch_count_size, 2u);
  put_bits(rep, off + m->tip_bit, m->tip_size, 0u);
  n = hid_decode_touch(&l, rep, sizeof(rep), c, HID_MAX_CONTACTS, &buttons);
  selftest_check("lifted dropped", n == 1 && c[0].x == 3000, &passed, &failed);

  /* 6. a palm-sized contact (width 90 of a 100-wide range) is dropped */
  {
    UINT32 palms = hid_palm_rejects();

    put_bits(rep, off + l.touch_count_bit, l.touch_count_size, 1u);
    put_bits(rep, off + m->tip_bit, m->tip_size, 1u);
    put_bits(rep, off + m->w_bit, m->w_size, 90u);
    n = hid_decode_touch(&l, rep, sizeof(rep), c, HID_MAX_CONTACTS, &buttons);
    selftest_check("palm dropped", n == 0 && hid_palm_rejects() == palms + 1u,
                   &passed, &failed);
  }

  /* 7. the other descriptor shape: one collection, Report Count = 2 */
  selftest_check("counted parse",
                 hid_parse_report(counted_desc, sizeof(counted_desc), &l) == 1,
                 &passed, &failed);
  selftest_check("counted contacts", l.touch_count == 2u, &passed, &failed);
  memset(rep, 0, sizeof(rep));
  put_bits(rep, l.contact[0].x_bit, l.contact[0].x_size, 111u);
  put_bits(rep, l.contact[0].y_bit, l.contact[0].y_size, 222u);
  put_bits(rep, l.contact[0].tip_bit, l.contact[0].tip_size, 1u);
  put_bits(rep, l.contact[1].x_bit, l.contact[1].x_size, 333u);
  put_bits(rep, l.contact[1].y_bit, l.contact[1].y_size, 444u);
  put_bits(rep, l.contact[1].tip_bit, l.contact[1].tip_size, 1u);
  n = hid_decode_touch(&l, rep, sizeof(rep), c, HID_MAX_CONTACTS, &buttons);
  selftest_check("counted decode", n == 2 && c[0].x == 111 && c[1].x == 333,
                 &passed, &failed);

  /* 7. a plain three-byte mouse still decodes through the same parser */
  {
    static const UINT8 mouse_desc[] = {
      0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,
      0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
      0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
      0x75, 0x05, 0x95, 0x01, 0x81, 0x01,
      0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
      0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
      0xC0
    };
    INT32 dx = 0;
    INT32 dy = 0;
    UINT8 btns = 0;

    selftest_check("mouse parse",
                   hid_parse_report(mouse_desc, sizeof(mouse_desc), &l) == 1,
                   &passed, &failed);
    selftest_check("mouse not touch", l.touch == 0u && l.mouse != 0u,
                   &passed, &failed);
    memset(rep, 0, sizeof(rep));
    rep[0] = 0x01u;
    rep[1] = 0x05u;
    rep[2] = 0xFBu;
    selftest_check("mouse decode",
                   hid_decode_pointer(&l, rep, 3u, &dx, &dy, NULL, &btns) == 1 &&
                       btns == 1u && dx == 5 && dy == -5,
                   &passed, &failed);
  }

  kputs("[HID] selftest: ");
  kputs_hex(passed);
  kputs(" checks passed, ");
  kputs_hex(failed);
  kputs(" failed\n");
}
