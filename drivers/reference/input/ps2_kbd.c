/**
 * Novus OS - PS/2 Set 1 keyboard decoder (clean-room implementation).
 *
 * Converts raw scan codes from the PS/2 controller into Novus nd_event_t
 * key events, maintaining modifier and LED state.
 */

#include "ps2_kbd.h"

typedef struct {
  UINT8  code;
  UINT32 plain;
  UINT32 shifted;
} ref_key_map_t;

#define REF_SPECIAL(code, key) {code, key, key}
#define REF_PRINT(code, lo, hi) {code, (UINT32)(lo), (UINT32)(hi)}

/* Standard Set 1 make codes; extended (E0) codes are handled separately. */
static const ref_key_map_t ref_kbd_map[] = {
  REF_SPECIAL(0x01u, ND_KEY_ESC),
  REF_PRINT(0x02u, '1', '!'), REF_PRINT(0x03u, '2', '@'),
  REF_PRINT(0x04u, '3', '#'), REF_PRINT(0x05u, '4', '$'),
  REF_PRINT(0x06u, '5', '%'), REF_PRINT(0x07u, '6', '^'),
  REF_PRINT(0x08u, '7', '&'), REF_PRINT(0x09u, '8', '*'),
  REF_PRINT(0x0Au, '9', '('), REF_PRINT(0x0Bu, '0', ')'),
  REF_PRINT(0x0Cu, '-', '_'), REF_PRINT(0x0Du, '=', '+'),
  REF_SPECIAL(0x0Eu, ND_KEY_BACK),
  REF_SPECIAL(0x0Fu, ND_KEY_TAB),
  REF_PRINT(0x10u, 'q', 'Q'), REF_PRINT(0x11u, 'w', 'W'),
  REF_PRINT(0x12u, 'e', 'E'), REF_PRINT(0x13u, 'r', 'R'),
  REF_PRINT(0x14u, 't', 'T'), REF_PRINT(0x15u, 'y', 'Y'),
  REF_PRINT(0x16u, 'u', 'U'), REF_PRINT(0x17u, 'i', 'I'),
  REF_PRINT(0x18u, 'o', 'O'), REF_PRINT(0x19u, 'p', 'P'),
  REF_PRINT(0x1Au, '[', '{'), REF_PRINT(0x1Bu, ']', '}'),
  REF_SPECIAL(0x1Cu, ND_KEY_ENTER),
  REF_PRINT(0x1Eu, 'a', 'A'), REF_PRINT(0x1Fu, 's', 'S'),
  REF_PRINT(0x20u, 'd', 'D'), REF_PRINT(0x21u, 'f', 'F'),
  REF_PRINT(0x22u, 'g', 'G'), REF_PRINT(0x23u, 'h', 'H'),
  REF_PRINT(0x24u, 'j', 'J'), REF_PRINT(0x25u, 'k', 'K'),
  REF_PRINT(0x26u, 'l', 'L'), REF_PRINT(0x27u, ';', ':'),
  REF_PRINT(0x28u, '\'', '"'), REF_PRINT(0x29u, '`', '~'),
  REF_PRINT(0x2Bu, '\\', '|'),
  REF_PRINT(0x2Cu, 'z', 'Z'), REF_PRINT(0x2Du, 'x', 'X'),
  REF_PRINT(0x2Eu, 'c', 'C'), REF_PRINT(0x2Fu, 'v', 'V'),
  REF_PRINT(0x30u, 'b', 'B'), REF_PRINT(0x31u, 'n', 'N'),
  REF_PRINT(0x32u, 'm', 'M'), REF_PRINT(0x33u, ',', '<'),
  REF_PRINT(0x34u, '.', '>'), REF_PRINT(0x35u, '/', '?'),
  REF_PRINT(0x37u, '*', '*'), REF_PRINT(0x39u, ' ', ' '),
  REF_SPECIAL(0x3Bu, ND_KEY_F1), REF_SPECIAL(0x3Cu, ND_KEY_F2),
  REF_SPECIAL(0x3Du, ND_KEY_F3), REF_SPECIAL(0x3Eu, ND_KEY_F4),
  REF_SPECIAL(0x3Fu, ND_KEY_F5), REF_SPECIAL(0x40u, ND_KEY_F6),
  REF_SPECIAL(0x41u, ND_KEY_F7), REF_SPECIAL(0x42u, ND_KEY_F8),
  REF_SPECIAL(0x43u, ND_KEY_F9), REF_SPECIAL(0x44u, ND_KEY_F10),
  REF_SPECIAL(0x57u, ND_KEY_F11), REF_SPECIAL(0x58u, ND_KEY_F12),
  REF_SPECIAL(0x47u, ND_KEY_HOME), REF_SPECIAL(0x48u, ND_KEY_UP),
  REF_SPECIAL(0x49u, ND_KEY_PGUP), REF_SPECIAL(0x4Bu, ND_KEY_LEFT),
  REF_SPECIAL(0x4Du, ND_KEY_RIGHT), REF_SPECIAL(0x4Fu, ND_KEY_END),
  REF_SPECIAL(0x50u, ND_KEY_DOWN), REF_SPECIAL(0x51u, ND_KEY_PGDN),
  REF_SPECIAL(0x52u, ND_KEY_HOME), REF_SPECIAL(0x53u, ND_KEY_DELETE)};

static const ref_key_map_t ref_kbd_ext_map[] = {
  REF_SPECIAL(0x1Cu, ND_KEY_ENTER),
  REF_SPECIAL(0x47u, ND_KEY_HOME), REF_SPECIAL(0x48u, ND_KEY_UP),
  REF_SPECIAL(0x49u, ND_KEY_PGUP), REF_SPECIAL(0x4Bu, ND_KEY_LEFT),
  REF_SPECIAL(0x4Du, ND_KEY_RIGHT), REF_SPECIAL(0x4Fu, ND_KEY_END),
  REF_SPECIAL(0x50u, ND_KEY_DOWN), REF_SPECIAL(0x51u, ND_KEY_PGDN),
  REF_SPECIAL(0x52u, ND_KEY_HOME), REF_SPECIAL(0x53u, ND_KEY_DELETE),
  REF_SPECIAL(0x5Bu, ND_KEY_HOME), REF_SPECIAL(0x5Cu, ND_KEY_END)};

VOID ref_ps2_kbd_init(ref_ps2_kbd_t *k, ref_ps2_ctrl_t *ctrl) {
  if (!k)
    return;
  *k      = (ref_ps2_kbd_t){0};
  k->ctrl = ctrl;
  k->leds = 0;
}

ref_status_t ref_ps2_kbd_sync_leds(ref_ps2_kbd_t *k) {
  if (!k || !k->ctrl)
    return REF_ERR_INVAL;
  return ref_ps2_send_kbd(k->ctrl, REF_PS2_KBD_SET_LEDS);
}

static UINT32 lookup(const ref_key_map_t *table, UINT32 count, UINT8 code,
                     UINT8 mods, BOOLEAN caps) {
  UINT32 i;
  for (i = 0; i < count; ++i) {
    if (table[i].code != code)
      continue;
    if (table[i].plain >= 'a' && table[i].plain <= 'z') {
      BOOLEAN upper = (mods & ND_MOD_SHIFT) != 0u;
      if (caps)
        upper = !upper;
      return upper ? table[i].shifted : table[i].plain;
    }
    return (mods & ND_MOD_SHIFT) ? table[i].shifted : table[i].plain;
  }
  return 0u;
}

BOOLEAN ref_ps2_kbd_poll(ref_ps2_kbd_t *k, nd_event_t *out) {
  UINT8   byte;
  BOOLEAN make;
  UINT32  key;

  if (!k || !k->ctrl || !out)
    return FALSE;
  while (ref_ps2_pop_kbd(k->ctrl, &byte)) {
    if (byte == 0xE0u) {
      k->prefix = 0xE0u;
      continue;
    }
    if (byte == 0xE1u) {
      k->prefix      = 0xE1u;
      k->pause_bytes = 0;
      continue;
    }
    if (k->prefix == 0xE1u) {
      /* Pause arrives as E1 1D 45 (make) with no break sequence. */
      if (++k->pause_bytes >= 2u) {
        k->prefix   = 0;
        out->type   = ND_EV_KEY;
        out->key    = ND_KEY_F11;
        out->mods   = k->mods;
        out->button = 0;
        out->x = out->y = out->dx = out->dy = 0;
        k->key_ticks++;
        return TRUE;
      }
      continue;
    }
    if (byte == 0xF0u) {
      k->break_next = TRUE;
      continue;
    }
    make          = !k->break_next;
    k->break_next = FALSE;

    if (k->prefix == 0xE0u) {
      k->prefix = 0;
      if (make && byte == 0x1Du) {
        k->mods |= ND_MOD_CTRL;
        continue;
      }
      if (make && byte == 0x38u) {
        k->mods |= ND_MOD_ALT;
        continue;
      }
      if (!make && byte == 0x1Du) {
        k->mods &= (UINT8)~ND_MOD_CTRL;
        continue;
      }
      if (!make && byte == 0x38u) {
        k->mods &= (UINT8)~ND_MOD_ALT;
        continue;
      }
      key = lookup(ref_kbd_ext_map,
                   sizeof(ref_kbd_ext_map) / sizeof(ref_kbd_ext_map[0]),
                   byte, k->mods, FALSE);
    } else {
      switch (byte) {
      case 0x1Du:
        if (make)
          k->mods |= ND_MOD_CTRL;
        else
          k->mods &= (UINT8)~ND_MOD_CTRL;
        continue;
      case 0x2Au:
        if (make)
          k->mods |= ND_MOD_SHIFT;
        else
          k->mods &= (UINT8)~ND_MOD_SHIFT;
        continue;
      case 0x36u:
        if (make)
          k->mods |= ND_MOD_SHIFT;
        else
          k->mods &= (UINT8)~ND_MOD_SHIFT;
        continue;
      case 0x38u:
        if (make)
          k->mods |= ND_MOD_ALT;
        else
          k->mods &= (UINT8)~ND_MOD_ALT;
        continue;
      case 0x3Au:
        if (make) {
          k->leds ^= REF_KBD_LED_CAPS;
          (VOID) ref_ps2_kbd_sync_leds(k);
        }
        continue;
      case 0x45u:
        if (make)
          k->leds ^= REF_KBD_LED_NUM;
        continue;
      case 0x46u:
        if (make)
          k->leds ^= REF_KBD_LED_SCROLL;
        continue;
      default:
        break;
      }
      key = lookup(ref_kbd_map,
                   sizeof(ref_kbd_map) / sizeof(ref_kbd_map[0]),
                   byte, k->mods, (k->leds & REF_KBD_LED_CAPS) != 0u);
    }
    if (!make || key == 0u)
      continue;
    out->type   = ND_EV_KEY;
    out->key    = key;
    out->mods   = k->mods;
    out->button = 0;
    out->x = out->y = out->dx = out->dy = 0;
    k->key_ticks++;
    return TRUE;
  }
  return FALSE;
}
