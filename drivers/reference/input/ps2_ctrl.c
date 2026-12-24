/**
 * Novus OS - PS/2 controller reference driver (clean-room implementation).
 *
 * Only the standard 8042 command set and PC AT port addresses are used; no
 * third-party source code is copied. All waits are bounded so a dead
 * controller can never hang the boot or a host test.
 */

#include "ps2_ctrl.h"

#define REF_PS2_WAIT_SPINS 4096u

static ref_status_t wait_output(const ref_ps2_ctrl_t *c, UINT8 *byte) {
  UINT32 i;
  for (i = 0; i < REF_PS2_WAIT_SPINS; ++i) {
    UINT8 st = ref_in8(&c->io, REF_PS2_STATUS);
    if (st & REF_PS2_ST_OUT_FULL) {
      if (byte)
        *byte = ref_in8(&c->io, REF_PS2_DATA_PORT);
      return REF_OK;
    }
    if ((st & (REF_PS2_ST_TIMEOUT | REF_PS2_ST_PARITY)) == 0) {
      ref_delay_us(&c->io, 1u);
    }
  }
  return REF_ERR_TIMEOUT;
}

static ref_status_t wait_input(const ref_ps2_ctrl_t *c) {
  UINT32 i;
  for (i = 0; i < REF_PS2_WAIT_SPINS; ++i) {
    if ((ref_in8(&c->io, REF_PS2_STATUS) & REF_PS2_ST_IN_FULL) == 0u) {
      return REF_OK;
    }
    ref_delay_us(&c->io, 1u);
  }
  return REF_ERR_TIMEOUT;
}

static VOID flush_output(ref_ps2_ctrl_t *c) {
  UINT8  dummy;
  UINT32 i;
  for (i = 0; i < 32u && wait_output(c, &dummy) == REF_OK; ++i) {
    c->dropped++;
  }
}

static ref_status_t command_expect(ref_ps2_ctrl_t *c, UINT8 cmd,
                                   UINT8 expect) {
  UINT8        reply = 0;
  ref_status_t rc    = wait_input(c);
  if (rc != REF_OK)
    return rc;
  ref_out8(&c->io, REF_PS2_CMD, cmd);
  rc = wait_output(c, &reply);
  if (rc != REF_OK)
    return rc;
  return reply == expect ? REF_OK : REF_ERR_IO;
}

static ref_status_t send_device(ref_ps2_ctrl_t *c, BOOLEAN aux, UINT8 byte) {
  ref_status_t rc;
  UINT8        echo;
  UINT32       tries;

  if (!c->ready)
    return REF_ERR_NODEV;
  for (tries = 0; tries < 3u; ++tries) {
    rc = wait_input(c);
    if (rc != REF_OK)
      return rc;
    if (aux)
      ref_out8(&c->io, REF_PS2_CMD, REF_PS2_CMD_WRITE_AUX);
    rc = wait_input(c);
    if (rc != REF_OK)
      return rc;
    ref_out8(&c->io, REF_PS2_DATA_PORT, byte);
    rc = wait_output(c, &echo);
    if (rc != REF_OK)
      return rc;
    /* Devices acknowledge commands with 0xFA; data bytes return 0xFE on
     * parity/retry requests, which we tolerate once. */
    if (echo == 0xFAu)
      return REF_OK;
    if (echo == 0xFEu)
      continue;
    return REF_ERR_IO;
  }
  return REF_ERR_IO;
}

static VOID push_byte(UINT8 *ring, UINT16 *head, UINT16 *tail, UINT8 byte) {
  UINT16 next = (UINT16)((*tail + 1u) % REF_PS2_RING_CAP);
  if (next == *head)
    return; /* full: drop the oldest byte */
  ring[*tail] = byte;
  *tail       = next;
}

static BOOLEAN pop_byte(UINT8 *ring, UINT16 *head, UINT16 *tail,
                        UINT8 *byte) {
  if (*head == *tail)
    return FALSE;
  *byte = ring[*head];
  *head = (UINT16)((*head + 1u) % REF_PS2_RING_CAP);
  return TRUE;
}

ref_status_t ref_ps2_probe(ref_ps2_ctrl_t *c, const ref_io_t *io) {
  ref_status_t rc;
  UINT8        ccb;

  if (!c || !io)
    return REF_ERR_INVAL;
  *c    = (ref_ps2_ctrl_t){0};
  c->io = *io;

  /* Quiet both ports before touching controller state. */
  ref_out8(&c->io, REF_PS2_CMD, REF_PS2_CMD_DISABLE_KBD);
  ref_out8(&c->io, REF_PS2_CMD, REF_PS2_CMD_DISABLE_AUX);
  flush_output(c);

  rc = command_expect(c, REF_PS2_CMD_SELF_TEST, 0x55u);
  if (rc != REF_OK)
    return rc;

  c->has_kbd = (command_expect(c, REF_PS2_CMD_TEST_KBD, 0x00u) == REF_OK);
  c->has_aux = (command_expect(c, REF_PS2_CMD_TEST_AUX, 0x00u) == REF_OK);

  rc = wait_input(c);
  if (rc != REF_OK)
    return rc;
  ref_out8(&c->io, REF_PS2_CMD, REF_PS2_CMD_READ_CCB);
  rc = wait_output(c, &ccb);
  if (rc != REF_OK)
    return rc;
  c->ccb = ccb;

  /* Clear the clock lines, enable both IRQs and port clocks according to
   * what answered the port tests. */
  c->ccb &= (UINT8) ~(REF_PS2_CCB_KBD_EN | REF_PS2_CCB_AUX_EN);
  c->ccb |= REF_PS2_CCB_SYS_FLAG;
  if (c->has_kbd)
    c->ccb |= REF_PS2_CCB_KBD_IRQ | REF_PS2_CCB_KBD_EN;
  if (c->has_aux)
    c->ccb |= REF_PS2_CCB_AUX_IRQ | REF_PS2_CCB_AUX_EN;

  rc = wait_input(c);
  if (rc != REF_OK)
    return rc;
  ref_out8(&c->io, REF_PS2_CMD, REF_PS2_CMD_WRITE_CCB);
  rc = wait_input(c);
  if (rc != REF_OK)
    return rc;
  ref_out8(&c->io, REF_PS2_DATA_PORT, c->ccb);

  if (c->has_kbd) {
    ref_out8(&c->io, REF_PS2_CMD, REF_PS2_CMD_ENABLE_KBD);
  }
  if (c->has_aux) {
    ref_out8(&c->io, REF_PS2_CMD, REF_PS2_CMD_ENABLE_AUX);
  }
  c->ready  = TRUE;
  c->status = REF_PS2_ST_SYS_FLAG |
              (c->has_kbd ? REF_PS2_ST_KBD_EN : 0u) |
              (c->has_aux ? REF_PS2_ST_AUX_EN : 0u);
  return (c->has_kbd || c->has_aux) ? REF_OK : REF_ERR_NODEV;
}

ref_status_t ref_ps2_send_kbd(ref_ps2_ctrl_t *c, UINT8 byte) {
  return send_device(c, FALSE, byte);
}

ref_status_t ref_ps2_send_aux(ref_ps2_ctrl_t *c, UINT8 byte) {
  return send_device(c, TRUE, byte);
}

ref_status_t ref_ps2_send_aux_raw(ref_ps2_ctrl_t *c, UINT8 byte) {
  ref_status_t rc;
  if (!c || !c->ready)
    return REF_ERR_NODEV;
  rc = wait_input(c);
  if (rc != REF_OK)
    return rc;
  ref_out8(&c->io, REF_PS2_CMD, REF_PS2_CMD_WRITE_AUX);
  rc = wait_input(c);
  if (rc != REF_OK)
    return rc;
  ref_out8(&c->io, REF_PS2_DATA_PORT, byte);
  return REF_OK;
}

ref_status_t ref_ps2_read_byte(ref_ps2_ctrl_t *c) {
  UINT8 st, byte;
  if (!c || !c->ready)
    return REF_ERR_NODEV;
  st = ref_in8(&c->io, REF_PS2_STATUS);
  if ((st & REF_PS2_ST_OUT_FULL) == 0u)
    return REF_ERR_NODEV;
  byte      = ref_in8(&c->io, REF_PS2_DATA_PORT);
  c->status = st;
  c->bytes_read++;
  if (st & REF_PS2_ST_IS_AUX) {
    push_byte(c->aux_ring, &c->aux_head, &c->aux_tail, byte);
  } else {
    push_byte(c->kbd_ring, &c->kbd_head, &c->kbd_tail, byte);
  }
  return REF_OK;
}

UINT32 ref_ps2_drain(ref_ps2_ctrl_t *c, UINT32 limit) {
  UINT32 n = 0;
  while (n < limit && ref_ps2_read_byte(c) == REF_OK)
    ++n;
  return n;
}

BOOLEAN ref_ps2_pop_kbd(ref_ps2_ctrl_t *c, UINT8 *byte) {
  return pop_byte(c->kbd_ring, &c->kbd_head, &c->kbd_tail, byte);
}

BOOLEAN ref_ps2_pop_aux(ref_ps2_ctrl_t *c, UINT8 *byte) {
  return pop_byte(c->aux_ring, &c->aux_head, &c->aux_tail, byte);
}
