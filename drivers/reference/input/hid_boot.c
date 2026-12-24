/**
 * Novus OS - USB HID boot report decoder (clean-room implementation).
 *
 * Walks HID short items with a small global-state stack and decodes boot
 * keyboard/mouse reports directly into Novus nd_event_t.
 */

#include "hid_boot.h"

typedef struct {
  UINT16 usage_page;
  INT32  logical_min;
  INT32  logical_max;
  UINT8  report_size;
  UINT8  report_count;
  UINT8  report_id;
} ref_hid_globals_t;

VOID ref_hid_init(ref_hid_t *h) {
  if (h)
    *h = (ref_hid_t){0};
}

static UINT32 item_value(const UINT8 *p, UINT32 size) {
  switch (size) {
  case 0u:
    return 0u;
  case 1u:
    return p[0];
  case 2u:
    return (UINT32)p[0] | ((UINT32)p[1] << 8);
  case 3u:
    return (UINT32)p[0] | ((UINT32)p[1] << 8) |
           ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
  default:
    return 0u;
  }
}

static INT32 item_signed(const UINT8 *p, UINT32 size) {
  UINT32 v = item_value(p, size);
  if (size == 1u && (v & 0x80u))
    return (INT32)v - 256;
  if (size == 2u && (v & 0x8000u))
    return (INT32)v - 65536;
  return (INT32)v;
}

ref_status_t ref_hid_parse_descriptor(ref_hid_t *h, const UINT8 *desc,
                                      UINT32 length) {
  ref_hid_globals_t g = {0};
  ref_hid_globals_t stack[REF_HID_STACK_DEPTH];
  UINT8             sp          = 0;
  UINT16            local_usage = 0;
  UINT8             collection  = 0;
  UINT32            pos         = 0;

  if (!h || !desc)
    return REF_ERR_INVAL;
  *h = (ref_hid_t){0};

  while (pos < length) {
    UINT8  head   = desc[pos++];
    UINT32 size   = (UINT32)(head & 0x03u);
    UINT32 nbytes = (size == 3u) ? 4u : size;
    UINT32 type   = (UINT32)(head >> 2) & 0x03u;
    UINT32 tag    = (UINT32)(head >> 4);
    UINT32 val;

    if (type == 3u) { /* long item: bDataSize, bLongItemTag, data */
      if (pos + 2u > length)
        return REF_ERR_INVAL;
      pos += 2u + desc[pos - 2u];
      continue;
    }
    if (pos + nbytes > length)
      return REF_ERR_INVAL;
    val = item_value(desc + pos, size);
    pos += nbytes;

    if (type == 1u) { /* Global */
      switch (tag) {
      case 0x0u:
        g.usage_page = (UINT16)val;
        break;
      case 0x1u:
        g.logical_min = item_signed(desc + pos - nbytes, size);
        break;
      case 0x2u:
        g.logical_max = item_signed(desc + pos - nbytes, size);
        break;
      case 0x7u:
        g.report_size = (UINT8)val;
        break;
      case 0x9u:
        g.report_count = (UINT8)val;
        break;
      case 0x8u:
        g.report_id = (UINT8)val;
        break;
      case 0xAu:
        if (sp < REF_HID_STACK_DEPTH)
          stack[sp++] = g;
        break;
      case 0xBu:
        if (sp > 0u)
          g = stack[--sp];
        break;
      default:
        break;
      }
    } else if (type == 2u) { /* Local */
      if (tag == 0x0u)
        local_usage = (UINT16)val;
    } else if (type == 0u) { /* Main */
      if (tag == 0xAu) {     /* Collection */
        collection++;
        if (g.usage_page == REF_HID_PAGE_KEYBOARD)
          h->keyboard = TRUE;
        if (g.usage_page == REF_HID_PAGE_GENERIC && local_usage == 0x02u) {
          h->mouse = TRUE;
        }
      } else if (tag == 0xBu) { /* End Collection */
        if (collection > 0u)
          collection--;
      } else if (tag == 0x8u && collection > 0u) { /* Input */
        if (h->field_count < REF_HID_MAX_FIELDS && g.report_size > 0u &&
            g.report_count > 0u) {
          ref_hid_field_t *f = &h->fields[h->field_count++];
          f->usage_page      = g.usage_page;
          f->usage           = local_usage;
          f->bits            = g.report_size;
          f->count           = g.report_count;
          f->report_id       = g.report_id;
          f->logical_min     = g.logical_min;
          f->logical_max     = g.logical_max;
          if (g.usage_page == REF_HID_PAGE_KEYBOARD)
            h->keyboard = TRUE;
          if (g.usage_page == REF_HID_PAGE_GENERIC && local_usage == 0x02u) {
            h->mouse = TRUE;
          }
        }
      }
    }
  }
  h->report_id = g.report_id;
  return h->field_count > 0u ? REF_OK : REF_ERR_NODEV;
}

static UINT32 hid_key(UINT8 usage, UINT8 mods) {
  if (usage >= 0x04u && usage <= 0x1Du) {
    return (UINT32)('a' + (usage - 0x04u));
  }
  if (usage >= 0x1Eu && usage <= 0x27u) {
    return (usage == 0x27u) ? (UINT32)'0'
                            : (UINT32)('1' + (usage - 0x1Eu));
  }
  switch (usage) {
  case 0x28u:
    return ND_KEY_ENTER;
  case 0x29u:
    return ND_KEY_ESC;
  case 0x2Au:
    return ND_KEY_BACK;
  case 0x2Bu:
    return ND_KEY_TAB;
  case 0x2Cu:
    return (UINT32)' ';
  case 0x2Du:
    return (UINT32)'-';
  case 0x2Eu:
    return (UINT32)'=';
  case 0x35u:
    return (UINT32)'/';
  case 0x36u:
    return (UINT32)'\\';
  case 0x4Fu:
    return ND_KEY_RIGHT;
  case 0x50u:
    return ND_KEY_LEFT;
  case 0x51u:
    return ND_KEY_DOWN;
  case 0x52u:
    return ND_KEY_UP;
  case 0x3Au:
    return ND_KEY_F1;
  case 0x3Bu:
    return ND_KEY_F2;
  case 0x3Cu:
    return ND_KEY_F3;
  case 0x3Du:
    return ND_KEY_F4;
  case 0x3Eu:
    return ND_KEY_F5;
  case 0x3Fu:
    return ND_KEY_F6;
  case 0x40u:
    return ND_KEY_F7;
  case 0x41u:
    return ND_KEY_F8;
  case 0x42u:
    return ND_KEY_F9;
  case 0x43u:
    return ND_KEY_F10;
  case 0x44u:
    return ND_KEY_F11;
  case 0x45u:
    return ND_KEY_F12;
  case 0x49u:
    return ND_KEY_HOME;
  case 0x4Bu:
    return ND_KEY_PGUP;
  case 0x4Cu:
    return ND_KEY_DELETE;
  case 0x4Du:
    return ND_KEY_END;
  case 0x4Eu:
    return ND_KEY_PGDN;
  default:
    break;
  }
  if (mods & ND_MOD_SHIFT) {
    if (usage >= 0x04u && usage <= 0x1Du)
      return (UINT32)('A' + (usage - 0x04u));
  }
  return 0u;
}

BOOLEAN ref_hid_keyboard_report(ref_hid_t *h, const UINT8 *report,
                                UINT32 length, nd_event_t *out) {
  UINT8  mods, i;
  UINT32 offset = 0;

  if (!h || !report || !out)
    return FALSE;
  if (h->report_id != 0u) {
    if (length < 2u || report[0] != h->report_id)
      return FALSE;
    offset = 1u;
  }
  if (length < offset + 8u)
    return FALSE;
  mods        = (UINT8)(((report[offset] & 0x11u) ? ND_MOD_CTRL : 0u) |
                 ((report[offset] & 0x22u) ? ND_MOD_SHIFT : 0u) |
                 ((report[offset] & 0x44u) ? ND_MOD_ALT : 0u));
  h->kbd_mods = mods;

  /* Drain keys queued by the previous report before decoding a new one. */
  if (h->kbd_pending_len > 0u) {
    UINT8 code = h->kbd_pending[0];
    UINT8 n;
    for (n = 1u; n < h->kbd_pending_len; ++n) {
      h->kbd_pending[n - 1u] = h->kbd_pending[n];
    }
    h->kbd_pending_len--;
    out->type   = ND_EV_KEY;
    out->key    = hid_key(code, mods);
    out->mods   = mods;
    out->button = 0;
    out->x = out->y = out->dx = out->dy = 0;
    return TRUE;
  }

  /* Diff against the previous key set, commit it now, then emit the newly
   * pressed keys one call at a time. */
  h->kbd_pending_len = 0;
  for (i = 0; i < 6u; ++i) {
    UINT8   code = report[offset + 2u + i];
    BOOLEAN seen = FALSE;
    UINT32  j;
    for (j = 0; j < 6u; ++j) {
      if (h->kbd_prev[j] == code && code != 0u)
        seen = TRUE;
    }
    if (code >= 0x04u && !seen && hid_key(code, mods) != 0u &&
        h->kbd_pending_len < 6u) {
      h->kbd_pending[h->kbd_pending_len++] = code;
    }
  }
  for (i = 0; i < 6u; ++i)
    h->kbd_prev[i] = report[offset + 2u + i];
  if (h->kbd_pending_len > 0u) {
    return ref_hid_keyboard_report(h, report, length, out);
  }
  return FALSE;
}

BOOLEAN ref_hid_mouse_report(ref_hid_t *h, const UINT8 *report,
                             UINT32 length, nd_event_t *out) {
  UINT8  buttons, b;
  INT16  dx, dy, wheel = 0;
  UINT32 offset = 0;

  if (!h || !report || !out)
    return FALSE;
  if (h->report_id != 0u) {
    if (length < 2u || report[0] != h->report_id)
      return FALSE;
    offset = 1u;
  }
  if (length < offset + 3u)
    return FALSE;
  b       = report[offset];
  buttons = (UINT8)(b & 0x07u);
  dx      = (INT16)(INT8)report[offset + 1u];
  dy      = (INT16)(INT8)report[offset + 2u];
  if (length >= offset + 4u)
    wheel = (INT16)(INT8)report[offset + 3u];

  out->type   = ND_EV_MOUSE_MOVE;
  out->button = 0;
  out->mods   = 0;
  out->x = out->y = 0;
  out->dx         = dx;
  out->dy         = dy;
  out->key        = 0;

  if (buttons != h->mouse_buttons) {
    UINT8 changed = (UINT8)(buttons ^ h->mouse_buttons);
    if (changed & 0x01u) {
      out->type   = (buttons & 0x01u) ? ND_EV_MOUSE_DOWN : ND_EV_MOUSE_UP;
      out->button = ND_BUTTON_LEFT;
    } else if (changed & 0x02u) {
      out->type   = (buttons & 0x02u) ? ND_EV_MOUSE_DOWN : ND_EV_MOUSE_UP;
      out->button = ND_BUTTON_RIGHT;
    } else if (changed & 0x04u) {
      out->type   = (buttons & 0x04u) ? ND_EV_MOUSE_DOWN : ND_EV_MOUSE_UP;
      out->button = ND_BUTTON_MIDDLE;
    }
    h->mouse_buttons = buttons;
    return TRUE;
  }
  if (wheel != 0) {
    out->type = ND_EV_WHEEL;
    out->dx   = 0;
    out->dy   = wheel;
    return TRUE;
  }
  return (dx != 0 || dy != 0) ? TRUE : FALSE;
}
