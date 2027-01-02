/**
 * Host unit tests for the Novus reference input drivers.
 *
 * A small simulated i8042 controller exercises the real probe, keyboard,
 * mouse and HID state machines without hardware or Linux headers.
 */

#include <stdio.h>
#include <string.h>
#include "ps2_ctrl.h"
#include "ps2_kbd.h"
#include "ps2_mouse.h"
#include "hid_boot.h"

typedef struct {
  UINT8   status;
  UINT8   data;
  UINT8   ccb;
  UINT8   cmd;
  UINT8   pending_cmd;
  UINT8   aux_id;
  UINT8   fifo_data[32];
  UINT8   fifo_aux[32];
  UINT8   fifo_head;
  UINT8   fifo_tail;
  BOOLEAN has_kbd;
  BOOLEAN has_aux;
  UINT32  delays;
} fake_i8042_t;

static void queue_byte(fake_i8042_t *f, UINT8 byte, BOOLEAN aux) {
  UINT8 next = (UINT8)((f->fifo_tail + 1u) % 32u);
  if (next == f->fifo_head)
    return;
  f->fifo_data[f->fifo_tail] = byte;
  f->fifo_aux[f->fifo_tail]  = aux ? 1u : 0u;
  f->fifo_tail               = next;
  f->status                  = 0x04u | REF_PS2_ST_OUT_FULL |
              (aux ? REF_PS2_ST_IS_AUX : 0u);
}

static void dequeue_byte(fake_i8042_t *f) {
  if (f->fifo_head == f->fifo_tail) {
    f->status &= (UINT8)~REF_PS2_ST_OUT_FULL;
    return;
  }
  f->data   = f->fifo_data[f->fifo_head];
  f->status = 0x04u | REF_PS2_ST_OUT_FULL |
              (f->fifo_aux[f->fifo_head] ? REF_PS2_ST_IS_AUX : 0u);
  f->fifo_head = (UINT8)((f->fifo_head + 1u) % 32u);
}

static UINT8 fake_in8(UINT16 port, VOID *ctx) {
  fake_i8042_t *f = (fake_i8042_t *)ctx;
  if (port == REF_PS2_STATUS) {
    if ((f->status & REF_PS2_ST_OUT_FULL) != 0u &&
        f->fifo_head == f->fifo_tail) {
      f->status &= (UINT8)~REF_PS2_ST_OUT_FULL;
    }
    return f->status;
  }
  if (port == REF_PS2_DATA_PORT) {
    dequeue_byte(f);
    return f->data;
  }
  return 0xFFu;
}

static void fake_out8(UINT16 port, UINT8 value, VOID *ctx) {
  fake_i8042_t *f = (fake_i8042_t *)ctx;
  if (port == REF_PS2_CMD) {
    f->cmd = value;
    switch (value) {
    case REF_PS2_CMD_READ_CCB:
      queue_byte(f, f->ccb, FALSE);
      break;
    case REF_PS2_CMD_SELF_TEST:
      queue_byte(f, 0x55u, FALSE);
      break;
    case REF_PS2_CMD_TEST_KBD:
      queue_byte(f, f->has_kbd ? 0x00u : 0x01u, FALSE);
      break;
    case REF_PS2_CMD_TEST_AUX:
      queue_byte(f, f->has_aux ? 0x00u : 0x01u, FALSE);
      break;
    case REF_PS2_CMD_WRITE_AUX:
      f->pending_cmd = REF_PS2_CMD_WRITE_AUX;
      break;
    default:
      break;
    }
    return;
  }
  if (port == REF_PS2_DATA_PORT) {
    if (f->cmd == REF_PS2_CMD_WRITE_CCB) {
      f->ccb = value;
      f->cmd = 0;
      return;
    }
    if (f->pending_cmd == REF_PS2_CMD_WRITE_AUX) {
      f->pending_cmd = 0;
      /* A real PS/2 mouse ACKs every command before its reply data:
       * Get Device ID answers 0xFA then the ID, not the ID alone. */
      queue_byte(f, 0xFAu, TRUE);
      if (value == 0xF2u) {
        queue_byte(f, f->aux_id, TRUE);
      }
      return;
    }
    if (value == 0xF2u && f->has_kbd) {
      queue_byte(f, 0xABu, FALSE);
    } else {
      queue_byte(f, 0xFAu, FALSE);
    }
  }
}

static VOID fake_delay(UINT32 us, VOID *ctx) {
  fake_i8042_t *f = (fake_i8042_t *)ctx;
  (VOID) us;
  f->delays++;
}

static ref_io_t fake_io(fake_i8042_t *f) {
  ref_io_t io = {0};
  io.in8      = fake_in8;
  io.out8     = fake_out8;
  io.delay_us = fake_delay;
  io.ctx      = f;
  return io;
}

#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return 1;                                                       \
    }                                                                 \
  } while (0)

static int test_ps2_keyboard(void) {
  fake_i8042_t   f = {0};
  ref_io_t       io;
  ref_ps2_ctrl_t ctrl;
  ref_ps2_kbd_t  kbd;
  nd_event_t     ev;
  f.has_kbd = TRUE;
  f.has_aux = TRUE;
  f.aux_id  = 0x03u;
  io        = fake_io(&f);
  CHECK(ref_ps2_probe(&ctrl, &io) == REF_OK);
  CHECK(ctrl.has_kbd && ctrl.has_aux);
  CHECK((ctrl.ccb & (REF_PS2_CCB_KBD_IRQ | REF_PS2_CCB_AUX_IRQ)) ==
        (REF_PS2_CCB_KBD_IRQ | REF_PS2_CCB_AUX_IRQ));
  ref_ps2_kbd_init(&kbd, &ctrl);

  queue_byte(&f, 0x1Eu, FALSE); /* 'a' */
  CHECK(ref_ps2_drain(&ctrl, 8) == 1u);
  CHECK(ref_ps2_kbd_poll(&kbd, &ev) && ev.key == 'a' && ev.mods == 0u);

  queue_byte(&f, 0x2Au, FALSE); /* LShift down */
  queue_byte(&f, 0x1Eu, FALSE); /* 'a' -> 'A' */
  CHECK(ref_ps2_drain(&ctrl, 8) == 2u);
  CHECK(ref_ps2_kbd_poll(&kbd, &ev) && ev.key == 'A' &&
        (ev.mods & ND_MOD_SHIFT) != 0u); /* shift alone emits no character */
  CHECK(!ref_ps2_kbd_poll(&kbd, &ev));
  queue_byte(&f, 0xF0u, FALSE); /* LShift break */
  queue_byte(&f, 0x2Au, FALSE);
  CHECK(ref_ps2_drain(&ctrl, 8) == 2u);
  CHECK(!ref_ps2_kbd_poll(&kbd, &ev));

  queue_byte(&f, 0x3Au, FALSE); /* Caps Lock on */
  queue_byte(&f, 0x1Eu, FALSE); /* now 'A' without shift */
  CHECK(ref_ps2_drain(&ctrl, 8) == 2u);
  CHECK(ref_ps2_kbd_poll(&kbd, &ev) && ev.key == 'A' && ev.mods == 0u &&
        (kbd.leds & REF_KBD_LED_CAPS) != 0u);
  CHECK(!ref_ps2_kbd_poll(&kbd, &ev));

  queue_byte(&f, 0xE0u, FALSE); /* extended Up */
  queue_byte(&f, 0x48u, FALSE);
  CHECK(ref_ps2_drain(&ctrl, 8) == 2u);
  CHECK(ref_ps2_kbd_poll(&kbd, &ev) && ev.key == ND_KEY_UP);
  printf("input.ps2-keyboard: PASS\n");
  return 0;
}

static int test_ps2_mouse(void) {
  fake_i8042_t    f = {0};
  ref_io_t        io;
  ref_ps2_ctrl_t  ctrl;
  ref_ps2_mouse_t mouse;
  nd_event_t      ev;
  f.has_kbd = TRUE;
  f.has_aux = TRUE;
  f.aux_id  = 0x03u;
  io        = fake_io(&f);
  CHECK(ref_ps2_probe(&ctrl, &io) == REF_OK);
  ref_ps2_mouse_init(&mouse, &ctrl);
  CHECK(ref_ps2_mouse_probe(&mouse) == REF_OK);
  CHECK(mouse.expected == REF_MOUSE_PACKET_4);

  queue_byte(&f, 0x09u, TRUE); /* left button + bit3 */
  queue_byte(&f, 0x0Au, TRUE); /* dx = +10 */
  queue_byte(&f, 0xFBu, TRUE); /* dy = -5 */
  queue_byte(&f, 0x01u, TRUE); /* wheel = +1 */
  CHECK(ref_ps2_drain(&ctrl, 8) == 4u);
  CHECK(ref_ps2_mouse_poll(&mouse, &ev));
  CHECK(ev.type == ND_EV_MOUSE_DOWN && ev.button == ND_BUTTON_LEFT);
  CHECK(mouse.wheel == 1);

  queue_byte(&f, 0x08u, TRUE); /* button released */
  queue_byte(&f, 0x00u, TRUE);
  queue_byte(&f, 0x00u, TRUE);
  queue_byte(&f, 0x00u, TRUE);
  CHECK(ref_ps2_drain(&ctrl, 8) == 4u);
  CHECK(ref_ps2_mouse_poll(&mouse, &ev) &&
        ev.type == ND_EV_MOUSE_UP && ev.button == ND_BUTTON_LEFT);

  /* Overflowed packet header must be discarded and the next packet parsed. */
  queue_byte(&f, 0xC8u, TRUE);
  queue_byte(&f, 0x00u, TRUE);
  queue_byte(&f, 0x00u, TRUE);
  queue_byte(&f, 0x00u, TRUE);
  queue_byte(&f, 0x1Fu, TRUE); /* valid: bit3 + |dx| MSB set, dx = -1 */
  queue_byte(&f, 0xFFu, TRUE);
  queue_byte(&f, 0x00u, TRUE);
  queue_byte(&f, 0x00u, TRUE);
  CHECK(ref_ps2_drain(&ctrl, 16) == 8u);
  CHECK(ref_ps2_mouse_poll(&mouse, &ev) && ev.dx == -1);
  CHECK(mouse.resyncs == 1u);
  printf("input.ps2-mouse: PASS\n");
  return 0;
}

static int test_hid(void) {
  /* Minimal boot keyboard + boot mouse descriptor built from HID short items. */
  static const UINT8 desc[] = {
    0x05u, 0x01u,                             /* Usage Page(Generic Desktop) */
    0x09u, 0x06u,                             /* Usage(Keyboard) */
    0xA1u, 0x01u,                             /* Collection(Application) */
    0x05u, 0x07u,                             /*   Usage Page(Keyboard) */
    0x75u, 0x01u, 0x95u, 0x08u, 0x81u, 0x02u, /* modifiers, 8 x 1 bit */
    0x75u, 0x08u, 0x95u, 0x06u, 0x81u, 0x00u, /* 6 keycodes */
    0xC0u,                                    /* End Collection */
    0x05u, 0x01u, 0x09u, 0x02u, 0xA1u, 0x01u, /* Mouse collection */
    0x75u, 0x01u, 0x95u, 0x03u, 0x81u, 0x02u, /* buttons */
    0x75u, 0x08u, 0x95u, 0x02u, 0x81u, 0x06u, /* dx, dy */
    0xC0u};
  static const UINT8 kbd_report[8]   = {0, 0, 0x04u, 0x05u, 0, 0, 0, 0};
  static const UINT8 mouse_report[4] = {0x01u, 0xFEu, 0x02u, 0xFFu};
  ref_hid_t          h;
  nd_event_t         ev;
  UINT32             count = 0;

  ref_hid_init(&h);
  CHECK(ref_hid_parse_descriptor(&h, desc, sizeof(desc)) == REF_OK);
  CHECK(h.keyboard && h.mouse && h.field_count == 4u);

  CHECK(ref_hid_keyboard_report(&h, kbd_report, sizeof(kbd_report), &ev) &&
        ev.key == 'a');
  CHECK(ref_hid_keyboard_report(&h, kbd_report, sizeof(kbd_report), &ev) &&
        ev.key == 'b');
  CHECK(!ref_hid_keyboard_report(&h, kbd_report, sizeof(kbd_report), &ev));
  CHECK(ref_hid_mouse_report(&h, mouse_report, sizeof(mouse_report), &ev) &&
        ev.type == ND_EV_MOUSE_DOWN && ev.button == ND_BUTTON_LEFT);
  CHECK(ref_hid_mouse_report(&h, mouse_report, sizeof(mouse_report), &ev) &&
        ev.type == ND_EV_WHEEL && ev.dy == -1);

  {
    static const UINT8 idle_report[4] = {0x01u, 0x00u, 0x00u, 0x00u};
    while (ref_hid_mouse_report(&h, idle_report, sizeof(idle_report), &ev)) {
      count++;
    }
  }
  CHECK(count == 0u);
  printf("input.hid-boot: PASS\n");
  return 0;
}

int main(void) {
  if (test_ps2_keyboard() || test_ps2_mouse() || test_hid())
    return 1;
  printf("input: all reference tests passed\n");
  return 0;
}
