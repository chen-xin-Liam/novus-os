/**
 * Novus OS - PS/2 mouse decoder (clean-room implementation).
 *
 * Supports the standard 3-byte packet and the 4-byte IntelliMouse wheel
 * extension, including overflow resynchronisation and Novus nd_event_t
 * output for movement, buttons and wheel notches.
 */

#include "ps2_mouse.h"

VOID ref_ps2_mouse_init(ref_ps2_mouse_t *m, ref_ps2_ctrl_t *ctrl) {
  if (!m)
    return;
  *m          = (ref_ps2_mouse_t){0};
  m->ctrl     = ctrl;
  m->expected = REF_MOUSE_PACKET_3;
}

static UINT8 read_aux_id(ref_ps2_ctrl_t *ctrl) {
  UINT32 spins = 4096u;
  while (spins--) {
    UINT8 st = ref_in8(&ctrl->io, REF_PS2_STATUS);
    if (st & REF_PS2_ST_OUT_FULL) {
      UINT8 b = ref_in8(&ctrl->io, REF_PS2_DATA_PORT);
      if (st & REF_PS2_ST_IS_AUX)
        return b;
    }
    ref_delay_us(&ctrl->io, 1u);
  }
  return 0u;
}

ref_status_t ref_ps2_mouse_probe(ref_ps2_mouse_t *m) {
  ref_status_t       rc;
  UINT8              id          = 0;
  static const UINT8 wheel_seq[] = {
    0xF0u, 0x03u, /* 3 data bytes per packet */
    0xF3u, 0xC8u, /* 200 samples/sec */
    0xF3u, 0x64u, /* 100 samples/sec */
    0xF3u, 0x50u  /*  80 samples/sec (wheel ID trigger) */
  };
  UINT32 i;

  if (!m || !m->ctrl)
    return REF_ERR_INVAL;
  if (!m->ctrl->has_aux)
    return REF_ERR_NODEV;
  for (i = 0; i < sizeof(wheel_seq); ++i) {
    rc = ref_ps2_send_aux(m->ctrl, wheel_seq[i]);
    if (rc != REF_OK)
      return rc;
  }
  /* Every command byte is ACKed (0xFA) before the reply data. send_aux
   * consumes that ACK; the device ID then follows as its own AUX byte.
   * Sending 0xF2 raw left the ACK at the head of the queue, so real
   * IntelliMouse hardware read 0xFA as the ID and stayed in 3-byte mode. */
  rc = ref_ps2_send_aux(m->ctrl, 0xF2u);
  if (rc != REF_OK)
    return rc;
  id = read_aux_id(m->ctrl);
  if (id == 0x03u || id == 0x04u)
    m->expected = REF_MOUSE_PACKET_4;
  (VOID) ref_ps2_send_aux(m->ctrl, 0xF4u); /* enable streaming */
  return REF_OK;
}

static BOOLEAN signed_byte(UINT8 value, INT16 *out) {
  if ((value & 0x80u) != 0u) {
    *out = (INT16)((INT32)value - 256);
  } else {
    *out = (INT16)value;
  }
  return TRUE;
}

BOOLEAN ref_ps2_mouse_poll(ref_ps2_mouse_t *m, nd_event_t *out) {
  UINT8  byte;
  UINT8  b, buttons;
  INT16  dx, dy, wheel;
  UINT8 *p;

  if (!m || !m->ctrl || !out)
    return FALSE;
  while (ref_ps2_pop_aux(m->ctrl, &byte)) {
    /* After an overflow header, drop the rest of that damaged packet. */
    if (m->skip > 0u) {
      m->skip--;
      continue;
    }
    /* First byte must have bit 3 set; bits 6 & 7 together mark overflow. */
    if (m->index == 0u) {
      if ((byte & 0x08u) == 0u || (byte & 0xC0u) == 0xC0u) {
        m->resyncs++;
        m->skip = (UINT8)(m->expected - 1u);
        continue;
      }
    }
    p  = &m->packet[m->index];
    *p = byte;
    if (++m->index < m->expected)
      continue;

    m->index = 0;
    b        = m->packet[0];
    buttons  = (UINT8)(b & 0x07u);
    if (m->expected == REF_MOUSE_PACKET_4) {
      dx    = (INT16)(((UINT16)m->packet[1]) |
                   (((b & 0x10u) != 0u) ? 0xFF00u : 0u));
      dy    = (INT16)(((UINT16)m->packet[2]) |
                   (((b & 0x20u) != 0u) ? 0xFF00u : 0u));
      wheel = (INT16)(((UINT16)m->packet[3]) |
                      (((b & 0x40u) != 0u) ? 0xFF00u : 0u));
    } else {
      (VOID) signed_byte(m->packet[1], &dx);
      (VOID) signed_byte(m->packet[2], &dy);
      wheel = 0;
    }
    m->packets++;
    m->wheel = wheel;

    out->type   = ND_EV_MOUSE_MOVE;
    out->button = 0;
    out->mods   = 0;
    out->x = out->y = 0;
    out->dx         = dx;
    out->dy         = dy;
    out->key        = 0;

    if (buttons != m->buttons) {
      UINT8 changed = (UINT8)(buttons ^ m->buttons);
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
      m->buttons = buttons;
      return TRUE;
    }
    if (wheel != 0) {
      out->type = ND_EV_WHEEL;
      out->dx   = 0;
      out->dy   = wheel;
      return TRUE;
    }
    if (dx != 0 || dy != 0)
      return TRUE;
  }
  return FALSE;
}
